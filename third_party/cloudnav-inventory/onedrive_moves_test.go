package onedrive

import (
	"context"
	"encoding/json"
	"errors"
	"net/http"
	"net/http/httptest"
	"sync/atomic"
	"testing"
	"testing/synctest"
	"time"

	"github.com/rclone/rclone/fs"
	inventory "github.com/rclone/rclone/lib/cloudnavinventory"
	"github.com/rclone/rclone/lib/dircache"
	"github.com/rclone/rclone/lib/encoder"
	"github.com/rclone/rclone/lib/pacer"
	"github.com/rclone/rclone/lib/rest"
)

func TestCloudNavOneDriveMoves(t *testing.T) {
	ctx, config := fs.AddConfig(context.Background())
	config.LowLevelRetries = 4
	var notice map[string]any
	ctx = inventory.WithMoveReports(ctx, func(event map[string]any) { notice = event })
	check := inventory.BeginMoveCheck(ctx)
	name, attempts, deletes := "~draft", 0, 0
	owner := "D"
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		item := func(id, name, drive, parent, kind string) {
			_ = json.NewEncoder(w).Encode(map[string]any{"id": id, "name": name, "eTag": "\"etag\"",
				kind: map[string]any{}, "parentReference": map[string]string{"driveId": drive, "id": parent}})
		}
		switch r.URL.Path {
		case "/v2.0/drives/d/items/root":
			item("root", "root", "d", "", "folder")
		case "/v2.0/drives/d/items/dir":
			item("dir", "Docs", "d", "root", "folder")
		case "/v2.0/drives/d/items/old":
			if r.Method == "DELETE" {
				deletes++
				if r.Header.Get("If-Match") != "\"etag\"" {
					t.Error("unconditional deletion")
				}
				if deletes == 1 {
					w.WriteHeader(412)
				} else {
					w.WriteHeader(204)
				}
				return
			}
			attempts++
			if attempts == 1 {
				w.Header().Set("Retry-After", "1")
				w.WriteHeader(503)
				return
			}
			_ = json.NewEncoder(w).Encode(map[string]any{"id": "old", "name": name, "eTag": "\"etag\"", "file": map[string]any{},
				"parentReference": map[string]string{"driveId": "d", "id": "dir"},
				"shared": map[string]any{"scope": "users", "owner": map[string]any{"user": map[string]string{"id": owner}},
					"sharedBy": map[string]any{"user": map[string]string{"id": "d"}}}})
		case "/v2.0/drives/d/items/root:/Shared:":
			_ = json.NewEncoder(w).Encode(map[string]any{"id": "link", "name": "Shared", "parentReference": map[string]string{"id": "root", "driveId": "d"},
				"remoteItem": map[string]any{"id": "target", "name": "Other", "folder": map[string]any{}, "parentReference": map[string]string{"driveId": "s"}}})
		case "/v2.0/drives/s/items/file":
			item("file", "copy", "s", "target", "file")
		default:
			t.Errorf("unexpected request %s %s", r.Method, r.URL.Path)
			w.WriteHeader(404)
		}
	}))
	defer server.Close()
	f := &Fs{ci: config, driveID: "d", driveType: "personal", opt: Options{TenantURL: server.URL, Enc: encoder.EncodeLeftTilde},
		srv: rest.NewClient(server.Client()).SetErrorHandler(errorHandler), pacer: fs.NewPacer(ctx, pacer.NewDefault(pacer.MinSleep(time.Millisecond)))}
	f.dirCache = dircache.New("", "d#root", f)
	store, err := f.CloudNavMoveStore(ctx)
	if err != nil || store.Identity() != "onedrive:d:d#root" {
		t.Fatal(err)
	}
	want := inventory.MoveFile{Path: "Docs/~draft", ID: "d#old"}
	for _, spelling := range []string{"~draft", "～draft"} {
		name = spelling
		obj, tag, err := store.Lookup(ctx, want)
		if err != nil || obj.Remote() != want.Path || tag != "\"etag\"" {
			t.Fatal(spelling, err, tag)
		}
	}
	if notice["provider"] != "OneDrive" || notice["status"] != 503 || notice["retrySeconds"] != int64(1) ||
		!errors.Is(store.Trash(check, want.ID, "\"etag\""), inventory.ErrMoveRecheck) || deletes != 0 {
		t.Fatal("missing provider notice or stale delete after retry", notice)
	}
	if attempts != 3 {
		t.Fatal("missing bounded retry", attempts)
	}
	for _, unknown := range []string{"", "another"} {
		owner = unknown
		_, tag, err := store.Lookup(ctx, want)
		if err != nil || !errors.Is(store.Trash(ctx, want.ID, tag), inventory.ErrMoveUnsafe) {
			t.Fatal("sender mistaken for owner", unknown, err)
		}
	}
	owner = "D"
	for _, bad := range []string{"Docs/～draft", "Other/~draft", "~draft"} {
		if _, _, err := store.Lookup(ctx, inventory.MoveFile{Path: bad, ID: want.ID}); !errors.Is(err, inventory.ErrMoveUnsafe) {
			t.Fatal(bad, err)
		}
	}
	_, tag, err := store.Lookup(ctx, inventory.MoveFile{Path: "Shared/copy", ID: "s#file"})
	if err != nil || !errors.Is(store.Trash(ctx, "s#file", tag), inventory.ErrMoveUnsafe) {
		t.Fatal("shared destination", err)
	}
	if !errors.Is(store.Trash(ctx, want.ID, "*"), inventory.ErrMoveUnsafe) ||
		!errors.Is(store.Trash(ctx, want.ID, "\"etag\""), inventory.ErrMoveUnsafe) ||
		store.Trash(ctx, want.ID, "\"etag\"") != nil || deletes != 2 {
		t.Fatal("If-Match guard", deletes)
	}
}

func TestCloudNavConcurrentMoveFolders(t *testing.T) {
	synctest.Test(t, func(t *testing.T) {
		var folders inventory.MoveFolders
		var calls atomic.Int32
		release := make(chan struct{})
		lookup := func(string) (string, string, error) {
			calls.Add(1)
			<-release
			return "root", "Docs", nil
		}
		for i := range 8 {
			go func() {
				dir := "Docs"
				if i == 7 {
					dir = "Other"
				}
				err := folders.Check("root", "folder", dir, lookup)
				if (i == 7 && !errors.Is(err, inventory.ErrMoveUnsafe)) || (i != 7 && err != nil) {
					t.Errorf("unexpected result for %q: %v", dir, err)
				}
			}()
		}
		synctest.Wait()
		close(release)
		synctest.Wait()
		if calls.Load() != 1 {
			t.Errorf("expected a single parent lookup, got %d", calls.Load())
		}
	})
}
