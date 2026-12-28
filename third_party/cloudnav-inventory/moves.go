package cloudnavinventory

import (
	"context"
	"errors"
	"fmt"
	"path"
	"strings"
	"sync"
	"time"

	"github.com/rclone/rclone/fs"
	"golang.org/x/sync/singleflight"
)

// MoveFile is the exact lsjson snapshot in the mirrored move journal.
type MoveFile struct {
	Path, ID string
	Size     int64
	ModTime  time.Time
	Hashes   map[string]string
}

// A provider may set this only for an isolated object. Authorization, root,
// service and incomplete-response failures must stop the batch.
var ErrMoveUnsafe = errors.New("unsafe move")

type MoveStore interface {
	Identity() string
	Lookup(ctx context.Context, want MoveFile) (fs.Object, string, error)
	Trash(ctx context.Context, id, version string) error
}

// Share only short-lived parent lookups between workers. Each phase has
// fresh stores. File metadata and conditional mutation tokens are never cached.
type MoveFolders struct {
	entries sync.Map
	loads   singleflight.Group
}
type moveFolder struct {
	parent, name string
	until        time.Time
}

func (folders *MoveFolders) Check(root, parent, dir string, lookup func(string) (string, string, error)) error {
	for dir != "." {
		if parent == root || parent == "" || dir == "/" {
			return fmt.Errorf("unexpected parent: %w", ErrMoveUnsafe)
		}
		value, err, _ := folders.loads.Do(parent, func() (any, error) {
			if cached, ok := folders.entries.Load(parent); ok && !time.Now().After(cached.(moveFolder).until) {
				return cached, nil
			}
			next, name, err := lookup(parent)
			if err != nil {
				return nil, err
			}
			node := moveFolder{next, name, time.Now().Add(10 * time.Second)}
			folders.entries.Store(parent, node)
			return node, nil
		})
		if err != nil {
			return err
		}
		node := value.(moveFolder)
		if node.name != path.Base(dir) {
			return fmt.Errorf("folder name changed: %w", ErrMoveUnsafe)
		}
		parent, dir = node.parent, path.Dir(dir)
	}
	if parent != root {
		return fmt.Errorf("folder outside bound root: %w", ErrMoveUnsafe)
	}
	return nil
}

// Native identifiers must be a single opaque segment, never a URL or path.
func MoveID(id string) bool {
	return id != "" && id != "." && id != ".." && !strings.ContainsAny(id, "/\\?#%:\r\n\t\x00")
}

func MoveETag(tag string) bool {
	return len(tag) > 2 && tag[0] == '"' && tag[len(tag)-1] == '"' && !strings.ContainsAny(tag[1:len(tag)-1], "\"\r\n")
}
