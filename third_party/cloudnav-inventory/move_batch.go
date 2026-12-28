// Compiled into rclone's moveto package. One provider session per account and
// phase. Only the host can advance from verification to the mirrored checkpoint.
package moveto

import (
	"context"
	"crypto/sha256"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path"
	"strings"
	"sync"
	"time"

	"github.com/rclone/rclone/cmd"
	"github.com/rclone/rclone/fs"
	"github.com/rclone/rclone/fs/filter"
	"github.com/rclone/rclone/fs/hash"
	"github.com/rclone/rclone/fs/operations"
	inventory "github.com/rclone/rclone/lib/cloudnavinventory"
	"github.com/spf13/cobra"
	"golang.org/x/sync/errgroup"
)

type moveEntry struct {
	From, To                           string
	OnGoogle                           bool
	Original, Replacement, Destination inventory.MoveFile
	Retired                            bool
}

type moveRequest struct {
	Binding, Generation string
	Moves               []moveEntry
}

type moveProvider interface {
	CloudNavMoveStore(context.Context) (inventory.MoveStore, error)
}

func moveLookup(ctx context.Context, store inventory.MoveStore, want inventory.MoveFile) (fs.Object, string, error) {
	if want.ID == "" || strings.ContainsAny(want.ID, "\t\r\n") || len(want.Hashes) == 0 || want.Size < 0 || want.ModTime.IsZero() {
		return nil, "", fmt.Errorf("incomplete or shortcut identity: %w", inventory.ErrMoveUnsafe)
	}
	obj, version, err := store.Lookup(ctx, want)
	if err != nil {
		return nil, "", err
	}
	id, ok := obj.(fs.IDer)
	if !ok || id.ID() != want.ID || obj.Remote() != want.Path || version == "" || obj.Size() != want.Size ||
		!obj.ModTime(ctx).Truncate(obj.Fs().Precision()).Equal(want.ModTime) {
		return nil, "", fmt.Errorf("identity, size or date changed: %w", inventory.ErrMoveUnsafe)
	}
	for name, expected := range want.Hashes {
		var h hash.Type
		if h.Set(name) != nil || h == hash.None || expected == "" {
			return nil, "", fmt.Errorf("missing checksum: %w", inventory.ErrMoveUnsafe)
		}
		actual, err := obj.Hash(ctx, h)
		if err != nil {
			return nil, "", err
		}
		if actual != expected {
			return nil, "", fmt.Errorf("checksum changed: %w", inventory.ErrMoveUnsafe)
		}
	}
	return obj, version, nil
}

func (m moveEntry) check(ctx context.Context, one, google inventory.MoveStore, remove bool, previous string) (string, error) {
	source, target := one, google
	if m.OnGoogle {
		source, target = google, one
	}
	src, sv, err := moveLookup(ctx, source, m.Replacement)
	if err != nil {
		return "", fmt.Errorf("moved source: %w", err)
	}
	dst, dv, err := moveLookup(ctx, target, m.Destination)
	if err != nil {
		return "", fmt.Errorf("new copy: %w", err)
	}
	version := ""
	if remove && m.Retired {
		return "", inventory.ErrMoveUnsafe
	}
	if !m.Retired {
		_, version, err = moveLookup(ctx, target, m.Original)
		if err != nil {
			return "", fmt.Errorf("old copy: %w", err)
		}
		if !inventory.MoveETag(version) {
			return "", fmt.Errorf("old copy has no safe conditional version or ownership: %w", inventory.ErrMoveUnsafe)
		}
	}
	// A v2 journal lacks the new copy's version. Only reuse a byte comparison
	// for the same pair under the same bound roots and journal generation.
	data, err := json.Marshal([]any{m.Original, m.OnGoogle, m.Replacement, m.Destination, sv, dv})
	if err != nil {
		return "", err
	}
	pair := fmt.Sprintf("%x", sha256.Sum256(data))
	proof := fmt.Sprintf("%s:%x", pair, sha256.Sum256([]byte(version)))
	if !remove {
		if oldPair, _, _ := strings.Cut(previous, ":"); oldPair != pair {
			equal, err := operations.CheckIdenticalDownload(ctx, src, dst)
			if err != nil {
				return "", fmt.Errorf("byte comparison: %w", err)
			}
			if !equal {
				return "", fmt.Errorf("contents differ: %w", inventory.ErrMoveUnsafe)
			}
		} else if m.Retired {
			return previous, nil
		}
		return proof, nil
	}
	if previous != proof {
		return "", fmt.Errorf("object version changed or receipt missing: %w", inventory.ErrMoveUnsafe)
	}
	if err = ctx.Err(); err != nil {
		return "", err
	}
	if err = target.Trash(ctx, m.Original.ID, version); err != nil {
		return "", fmt.Errorf("conditional trash: %w", err)
	}
	return proof, nil
}

func runMoves(ctx context.Context, one, google inventory.MoveStore, request moveRequest, cache string, remove bool, out io.Writer) error {
	binding := fmt.Sprintf("%x", sha256.Sum256([]byte(one.Identity()+"\n"+google.Identity()+"\n")))
	if request.Binding != binding || request.Generation == "" || len(request.Moves) == 0 {
		return errors.New("invalid or unbound move manifest")
	}
	// Validate the full request before starting any workers. Never remove an
	// object also used as another destination, including via a shared alias.
	ids := make(map[string]int)
	paths := make(map[string]bool)
	for _, m := range request.Moves {
		if m.From != m.Original.Path || m.To != m.Destination.Path || m.To != m.Replacement.Path || m.Destination.Size != m.Replacement.Size {
			return errors.New("inconsistent move snapshots")
		}
		for _, p := range []string{m.From, m.To} {
			key := strings.ToLower(p)
			if p == "" || p == "." || p == ".." || strings.HasPrefix(p, "../") || path.Clean(p) != p || strings.HasPrefix(p, "/") ||
				strings.ContainsAny(p, "\\\r\n\x00") || strings.SplitN(key, "/", 2)[0] == ".cloudnav-history" || paths[key] {
				return fmt.Errorf("invalid or overlapping move path %q", p)
			}
			paths[key] = true
		}
		ids[m.Original.ID]++
		ids[m.Destination.ID]++
		ids[m.Replacement.ID]++
	}
	state := inventory.Load[string](cache, binding+":"+request.Generation)
	state.Cursor = "verified-pairs-v1"
	var mu sync.Mutex
	dirty := 0
	encoder := json.NewEncoder(out)
	group, work := errgroup.WithContext(ctx)
	group.SetLimit(8)
	for _, m := range request.Moves {
		if work.Err() != nil {
			break
		}
		group.Go(func() error {
			if err := work.Err(); err != nil {
				return err
			}
			mu.Lock()
			previous := state.Items[m.From]
			mu.Unlock()
			began := time.Now()
			var proof string
			var err error
			if ids[m.Original.ID] != 1 || ids[m.Destination.ID] != 1 || ids[m.Replacement.ID] != 1 {
				err = fmt.Errorf("ambiguous object ID: %w", inventory.ErrMoveUnsafe)
			} else if !remove {
				proof, err = m.check(work, one, google, false, previous)
			} else {
				for range 4 {
					proof, err = m.check(inventory.BeginMoveCheck(work), one, google, true, previous)
					if !errors.Is(err, inventory.ErrMoveRecheck) {
						break
					}
				}
			}
			mu.Lock()
			defer mu.Unlock()
			result := map[string]any{"object": m.From, "to": m.To, "level": "info", "msg": "Verified", "time": time.Now().UTC().Format(time.RFC3339Nano), "elapsedMs": time.Since(began).Milliseconds()}
			if err != nil {
				if !errors.Is(err, inventory.ErrMoveUnsafe) && !errors.Is(err, fs.ErrorObjectNotFound) {
					result["msg"], result["level"] = "Stopped", "error"
					_ = encoder.Encode(result)
					return fmt.Errorf("move %q -> %q: %w", m.From, m.To, err)
				}
				result["msg"], result["level"], result["reason"] = "Pending", "warning", err.Error()
			} else if remove {
				result["msg"] = "Deleted"
			} else if proof == previous {
				result["reused"] = true
			} else {
				state.Items[m.From] = proof
				dirty++
				if dirty >= 32 {
					if err := inventory.Save(work, cache, state); err != nil {
						return err
					}
					dirty = 0
				}
			}
			return encoder.Encode(result)
		})
	}
	err := group.Wait()
	if dirty > 0 {
		if saveErr := inventory.Save(ctx, cache, state); saveErr != nil && err == nil {
			return saveErr
		}
	}
	if err != nil {
		return err
	}
	return ctx.Err()
}

func init() {
	cmd.Root.AddCommand(&cobra.Command{
		Use: "cloudnav-moves onedrive google verify|remove manifest receipts", Hidden: true,
		Run: func(command *cobra.Command, args []string) {
			cmd.CheckArgs(5, 5, command, args)
			cmd.Run(false, false, command, func() error {
				ctx := inventory.WithMoveReports(context.Background(), func(event map[string]any) {
					event["phase"] = args[2]
					_ = json.NewEncoder(os.Stdout).Encode(event)
				})
				if (args[2] != "verify" && args[2] != "remove") || !filter.GetConfig(ctx).InActive() || fs.GetConfig(ctx).DryRun || fs.GetConfig(ctx).Interactive {
					return errors.New("invalid move phase or filters")
				}
				var request moveRequest
				data, err := os.ReadFile(args[3])
				if err != nil {
					return err
				}
				if err = json.Unmarshal(data, &request); err != nil {
					return err
				}
				var stores [2]inventory.MoveStore
				for i := range stores {
					f, ok := cmd.NewFsDir(args[i:]).(moveProvider)
					if !ok {
						return errors.New("unsupported move provider")
					}
					stores[i], err = f.CloudNavMoveStore(ctx)
					if err != nil {
						return err
					}
				}
				return runMoves(ctx, stores[0], stores[1], request, args[4], args[2] == "remove", os.Stdout)
			})
		},
	})
}
