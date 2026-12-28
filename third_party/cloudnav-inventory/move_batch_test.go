package moveto

import (
	"bytes"
	"context"
	"crypto/sha256"
	"fmt"
	"io"
	"path/filepath"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/rclone/rclone/fs"
	"github.com/rclone/rclone/fs/object"
	inventory "github.com/rclone/rclone/lib/cloudnavinventory"
)

type moveObject struct {
	*object.MemoryObject
	id    string
	opens *atomic.Int64
}

func (o *moveObject) ID() string { return o.id }
func (o *moveObject) Open(ctx context.Context, opts ...fs.OpenOption) (io.ReadCloser, error) {
	o.opens.Add(1)
	return o.MemoryObject.Open(ctx, opts...)
}

type moveMock struct {
	identity string
	opens    atomic.Int64
	changed  bool
	trashed  sync.Map
}

func (s *moveMock) Identity() string { return s.identity }
func (s *moveMock) Lookup(_ context.Context, f inventory.MoveFile) (fs.Object, string, error) {
	data, ver := "x", "\"v1\""
	if f.ID == "old-1" && s.changed {
		data = "z"
	}
	if f.ID == "old-2" && s.changed {
		return nil, "", inventory.ErrMoveUnsafe
	}
	if f.ID == "new-3" && s.changed {
		ver = "changed"
	}
	return &moveObject{object.NewMemoryObject(f.Path, f.ModTime, []byte(data)), f.ID, &s.opens}, ver, nil
}
func (s *moveMock) Trash(_ context.Context, id, version string) error {
	if version != "\"v1\"" || !strings.HasPrefix(id, "old-") {
		return fmt.Errorf("unconditional or incorrect trash")
	}
	if id == "old-4" {
		return inventory.ErrMoveUnsafe
	} // raced precondition
	s.trashed.Store(id, true)
	return nil
}

func TestCloudNavMoveBatch(t *testing.T) {
	ctx, ci := fs.AddConfig(context.Background())
	ci.BufferSize = 0
	one, google := &moveMock{identity: "one"}, &moveMock{identity: "google"}
	request := moveRequest{Binding: fmt.Sprintf("%x", sha256.Sum256([]byte("one\ngoogle\n"))), Generation: "resume"}
	const total = 1954
	for i := 0; i < total; i++ {
		file := func(folder, prefix string) inventory.MoveFile {
			return inventory.MoveFile{Path: fmt.Sprintf("%s/~%d", folder, i), ID: fmt.Sprintf("%s-%d", prefix, i), Size: 1,
				ModTime: time.Unix(1000, 0), Hashes: map[string]string{"md5": "9dd4e461268c8034f5c8564e155c67a6"}}
		}
		old, src, dst := file("old", "old"), file("new", "src"), file("new", "new")
		request.Moves = append(request.Moves, moveEntry{old.Path, src.Path, true, old, src, dst, false})
	}
	cache := filepath.Join(t.TempDir(), "proofs.json")
	var events bytes.Buffer
	run := func(remove bool) string {
		t.Helper()
		events.Reset()
		if err := runMoves(ctx, one, google, request, cache, remove, &events); err != nil {
			t.Fatal(err)
		}
		return events.String()
	}
	if got := strings.Count(run(false), "Verified"); got != total || one.opens.Load() != total || google.opens.Load() != total {
		t.Fatal(got, one.opens.Load(), google.opens.Load())
	}
	if got := strings.Count(run(false), "reused"); got != total || one.opens.Load() != total || google.opens.Load() != total {
		t.Fatal("duplicate downloads", got)
	}
	one.changed = true
	if got := strings.Count(run(true), "Pending"); got != 4 {
		t.Fatal("wrong pending count", got)
	}
	for i := 0; i < total; i++ {
		_, ok := one.trashed.Load(fmt.Sprintf("old-%d", i))
		if ok != (i < 1 || i > 4) {
			t.Fatal("incorrect removal", i, ok)
		}
	}
	request.Moves = request.Moves[:2]
	request.Moves[1].Original.ID = request.Moves[0].Destination.ID
	if strings.Count(run(true), "Pending") != 2 {
		t.Fatal("aliased ID was trusted")
	}
	request.Binding = "another account"
	if runMoves(ctx, one, google, request, cache, true, io.Discard) == nil {
		t.Fatal("unbound batch")
	}
}
