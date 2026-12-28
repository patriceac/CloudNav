package drive

import (
	"context"
	"encoding/json"
	"errors"
	"net/http"
	"net/http/httptest"
	"sync"
	"testing"
	"time"

	"github.com/rclone/rclone/fs"
	inventory "github.com/rclone/rclone/lib/cloudnavinventory"
	"github.com/rclone/rclone/lib/dircache"
	"github.com/rclone/rclone/lib/pacer"
	gdrive "google.golang.org/api/drive/v3"
	"google.golang.org/api/option"
)

func TestCloudNavGoogleMoves(t *testing.T) {
	ctx, _ := fs.AddConfig(context.Background())
	patches := 0
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		switch r.URL.Path {
		case "/files/root", "/files/account":
			_ = json.NewEncoder(w).Encode(map[string]any{"id": "account"})
		case "/files/g":
			if r.Method == "PATCH" {
				patches++
				var change gdrive.File
				if r.Header.Get("If-Match") != "\"tag\"" || json.NewDecoder(r.Body).Decode(&change) != nil || !change.Trashed {
					t.Error("unsafe update")
				}
				w.WriteHeader(412)
				return
			}
			_ = json.NewEncoder(w).Encode(map[string]any{"id": "g", "name": "moved", "mimeType": "text/plain", "md5Checksum": "abc", "ownedByMe": true,
				"parents": []string{"account"}, "version": "7", "modifiedTime": "2026-01-01T00:00:00.000Z", "size": "4"})
		default:
			t.Errorf("unexpected request %s %s", r.Method, r.URL.Path)
			w.WriteHeader(404)
		}
	}))
	defer server.Close()
	svc, err := gdrive.NewService(ctx, option.WithEndpoint(server.URL+"/"), option.WithoutAuthentication())
	if err != nil {
		t.Fatal(err)
	}
	f := &Fs{svc: svc, client: server.Client(), dirResourceKeys: new(sync.Map), opt: Options{V2DownloadMinSize: -1}, pacer: fs.NewPacer(ctx, pacer.NewDefault(pacer.MinSleep(time.Millisecond)))}
	f.dirCache = dircache.New("", "account", f)
	store, err := f.CloudNavMoveStore(ctx)
	if err != nil {
		t.Fatal(err)
	}
	obj, version, err := store.Lookup(ctx, inventory.MoveFile{Path: "moved", ID: "g"})
	if err != nil || obj.Size() != 4 || version != "read-only:7" {
		t.Fatal(err, version)
	}
	if !errors.Is(store.Trash(ctx, "g", version), inventory.ErrMoveUnsafe) || !errors.Is(store.Trash(ctx, "g", "\"tag\""), inventory.ErrMoveUnsafe) || patches != 1 {
		t.Fatal("conditional Google trash", patches)
	}
	if _, _, err := store.Lookup(ctx, inventory.MoveFile{Path: "other/moved", ID: "g"}); !errors.Is(err, inventory.ErrMoveUnsafe) {
		t.Fatal("wrong parent", err)
	}
}
