// Compiled into rclone's moveto package. A normal moveto may silently fall
// back to traversing the entire tree. CloudNav permits only a single DirMove.
package moveto

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"maps"
	"os"
	"path"
	"strings"
	"time"

	"github.com/rclone/rclone/cmd"
	"github.com/rclone/rclone/fs"
	"github.com/rclone/rclone/fs/filter"
	"github.com/rclone/rclone/fs/operations"
	"github.com/spf13/cobra"
)

type archiveFile struct {
	Path, ID string
	Size     int64
	ModTime  time.Time
	Hashes   map[string]string
}

var changed = errors.New("folder changed since review")

// Inspect unfiltered contents, including directories and native Google docs.
// Extra entries require the ordinary literal file list. Missing, changed or
// ambiguous reviewed paths invalidate the approval altogether.
func checkArchive(ctx context.Context, f fs.Fs, root string, files []archiveFile) (bool, error) {
	want := make(map[string]archiveFile, len(files))
	dirs := make(map[string]bool)
	for _, file := range files {
		want[file.Path] = file
		for p := path.Dir(file.Path); p != "." && p != "/"; p = path.Dir(p) {
			dirs[p] = true
		}
	}
	exact := true
	seen := make(map[string]bool)
	opt := operations.ListJSONOpt{Recurse: true, ShowHash: true}
	err := operations.ListJSON(ctx, f, root, &opt, func(item *operations.ListJSONItem) error {
		name, ok := strings.CutPrefix(item.Path, root+"/")
		if !ok || seen[name] {
			return changed
		}
		seen[name] = true
		if strings.Contains(item.ID, "\t") {
			exact = false // Google shortcut
		}
		if item.IsDir {
			exact = exact && dirs[name]
			delete(dirs, name)
			return nil
		}
		file, ok := want[name]
		if !ok {
			exact = false
			return nil
		}
		// Compare at the exact precision used by lsjson for this provider.
		if file.Size != item.Size || file.ID != item.ID || !maps.Equal(file.Hashes, item.Hashes) ||
			!file.ModTime.Equal(item.ModTime.When.Truncate(f.Precision())) {
			return changed
		}
		delete(want, name)
		return nil
	})
	if err != nil {
		return false, err
	}
	if len(want) != 0 || len(dirs) != 0 {
		return false, changed
	}
	return exact, nil
}

func archive(ctx context.Context, f fs.Fs, stamp, manifest string) error {
	var request struct {
		Folder string
		Files  []archiveFile
	}
	data, err := os.ReadFile(manifest)
	if err != nil {
		return err
	}
	if err = json.Unmarshal(data, &request); err != nil {
		return err
	}
	src := request.Folder
	if !filter.GetConfig(ctx).InActive() || len(request.Files) == 0 || src == "" || src == "." ||
		path.Clean(src) != src || strings.HasPrefix(src, "/") || strings.HasPrefix(src, "..") ||
		strings.HasPrefix(src, ".CloudNav-history") || strings.ContainsAny(src+stamp, "\\") ||
		len(stamp) != 38 || stamp[0] != '{' || stamp[37] != '}' || strings.Contains(stamp, "/") {
		return errors.New("invalid folder archive request")
	}
	move := f.Features().DirMove
	individual := func() error { fmt.Print("individual"); return nil }
	if move == nil {
		return individual()
	}
	// Resolve each component once, rejecting duplicate paths and shortcuts.
	parent := ""
	for _, part := range strings.Split(src, "/") {
		entries, err := f.List(ctx, parent)
		if err != nil {
			return err
		}
		parent = path.Join(parent, part)
		found := false
		for _, entry := range entries {
			if entry.Remote() != parent {
				continue
			}
			dir, ok := entry.(fs.Directory)
			if found || !ok {
				return changed
			}
			if strings.Contains(dir.ID(), "\t") {
				return individual()
			}
			found = true
		}
		if !found {
			return changed
		}
	}
	exact, err := checkArchive(ctx, f, src, request.Files)
	if err != nil {
		return err
	}
	if !exact || operations.SkipDestructive(ctx, f, "archive folder") {
		return individual()
	}
	dst := path.Join(".CloudNav-history", stamp, src)
	if err = move(ctx, f, src, dst); errors.Is(err, fs.ErrorCantDirMove) {
		return individual()
	} else if err != nil {
		return err
	}
	// An unrelated writer can still race the provider's move request.
	if exact, err = checkArchive(ctx, f, dst, request.Files); err != nil || !exact {
		if restore := move(ctx, f, dst, src); restore != nil {
			return fmt.Errorf("archive verification failed, folder retained in history: %w", restore)
		}
		return fmt.Errorf("folder restored: %w", changed)
	}
	fmt.Print("archived")
	return nil
}

func init() {
	cmd.Root.AddCommand(&cobra.Command{
		Use: "cloudnav-archive root stamp manifest", Hidden: true,
		Run: func(command *cobra.Command, args []string) {
			cmd.CheckArgs(3, 3, command, args)
			f := cmd.NewFsDir(args)
			cmd.Run(false, false, command, func() error {
				return archive(context.Background(), f, args[1], args[2])
			})
		},
	})
}
