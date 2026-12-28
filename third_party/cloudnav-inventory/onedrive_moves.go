package onedrive

import (
	"context"
	"fmt"
	"net/http"
	"path"
	"strings"

	"github.com/rclone/rclone/backend/onedrive/api"
	"github.com/rclone/rclone/fs"
	inventory "github.com/rclone/rclone/lib/cloudnavinventory"
)

type cloudNavOneMoves struct {
	f       *Fs
	root    string
	folders inventory.MoveFolders
}

func (f *Fs) CloudNavMoveStore(ctx context.Context) (inventory.MoveStore, error) {
	f.pacer = inventory.MovePacer(ctx, "OneDrive", f.pacer)
	root, err := f.dirCache.FindDir(ctx, "", false)
	if err != nil {
		return nil, err
	}
	s := &cloudNavOneMoves{f: f, root: root}
	item, err := s.get(ctx, root)
	if err != nil {
		return nil, err
	}
	if item.Folder == nil || item.GetID() != root || !strings.EqualFold(item.ParentReference.DriveID, f.driveID) {
		return nil, fmt.Errorf("OneDrive move root changed")
	}
	return s, nil
}

func (s *cloudNavOneMoves) Identity() string { return "onedrive:" + s.f.driveID + ":" + s.root }

func retryMove(ctx context.Context, resp *http.Response, err error) (bool, error) {
	retry, err := shouldRetry(ctx, resp, err)
	if retry && resp != nil {
		err = inventory.MoveHTTPError(err, resp.StatusCode, resp.Header.Get("Retry-After"))
	}
	return retry, err
}

func (s *cloudNavOneMoves) get(ctx context.Context, id string) (*api.Item, error) {
	drive, item, ok := strings.Cut(id, "#")
	if !ok || !inventory.MoveID(drive) || !inventory.MoveID(item) {
		return nil, inventory.ErrMoveUnsafe
	}
	opts := s.f.newOptsCall(id, "GET", "")
	var info *api.Item
	err := s.f.pacer.Call(func() (bool, error) {
		info = nil
		resp, err := s.f.srv.CallJSON(ctx, &opts, nil, &info)
		if resp != nil && resp.StatusCode == 404 {
			return false, fs.ErrorObjectNotFound
		}
		return retryMove(ctx, resp, err)
	})
	if err != nil {
		return nil, err
	}
	if info == nil || info.ParentReference == nil || info.ID == "" {
		return nil, fmt.Errorf("incomplete OneDrive response")
	}
	if info.ID != item || !strings.EqualFold(info.ParentReference.DriveID, drive) || info.RemoteItem != nil || info.Deleted != nil {
		return nil, fmt.Errorf("OneDrive ID or drive changed: %w", inventory.ErrMoveUnsafe)
	}
	// Graph can return different casing for a shared drive in different calls.
	info.ParentReference.DriveID = drive
	return info, nil
}

func (s *cloudNavOneMoves) Lookup(ctx context.Context, want inventory.MoveFile) (fs.Object, string, error) {
	f := s.f
	root, dir := s.root, path.Dir(want.Path)
	drive, _, _ := strings.Cut(want.ID, "#")
	shared := !strings.EqualFold(drive, f.driveID)
	if shared {
		// Follow only a real local folder shortcut into this specific drive.
		// Local alias names can differ from the shared target's own name.
		alias, rest, ok := strings.Cut(want.Path, "/")
		if !ok {
			return nil, "", inventory.ErrMoveUnsafe
		}
		link, resp, err := f.readMetaDataForPathRelativeToID(ctx, root, alias)
		if err != nil {
			if resp != nil && resp.StatusCode == 404 {
				return nil, "", fs.ErrorObjectNotFound
			}
			return nil, "", err
		}
		if link == nil || link.ParentReference == nil || link.ParentReference.GetID() != root ||
			f.opt.Enc.ToStandardName(link.Name) != alias || link.Deleted != nil || link.RemoteItem == nil ||
			link.RemoteItem.ParentReference == nil || link.RemoteItem.Folder == nil ||
			!strings.EqualFold(link.RemoteItem.ParentReference.DriveID, drive) || !inventory.MoveID(link.RemoteItem.ID) {
			return nil, "", fmt.Errorf("shared folder is not anchored to this root: %w", inventory.ErrMoveUnsafe)
		}
		root, dir = drive+"#"+link.RemoteItem.ID, path.Dir(rest)
	}
	info, err := s.get(ctx, want.ID)
	if err != nil {
		return nil, "", err
	}
	if info.File == nil || info.Folder != nil || info.Package != nil || info.ETag == "" ||
		f.opt.Enc.ToStandardName(info.Name) != path.Base(want.Path) {
		return nil, "", fmt.Errorf("OneDrive name, type or version changed: %w", inventory.ErrMoveUnsafe)
	}
	err = s.folders.Check(root, info.ParentReference.GetID(), dir, func(id string) (string, string, error) {
		folder, err := s.get(ctx, id)
		if err != nil {
			return "", "", err
		}
		if folder.Folder == nil {
			return "", "", inventory.ErrMoveUnsafe
		}
		return folder.ParentReference.GetID(), f.opt.Enc.ToStandardName(folder.Name), nil
	})
	if err != nil {
		return nil, "", err
	}
	version := info.ETag
	// SharedBy is the sender, not proof of ownership. A personal-drive
	// file shared out to named users is still controlled by its owner.
	ownedShare := info.Shared != nil && f.driveType == driveTypePersonal && info.Shared.Scope == "users" &&
		info.Shared.Owner.User.ID != "" && strings.EqualFold(info.Shared.Owner.User.ID, f.driveID)
	if shared || (info.Shared != nil && !ownedShare) {
		version = "read-only:" + version
	}
	obj, err := f.newObjectWithInfo(ctx, want.Path, info)
	return obj, version, err
}

func (s *cloudNavOneMoves) Trash(ctx context.Context, id, version string) error {
	drive, item, ok := strings.Cut(id, "#")
	if !ok || !strings.EqualFold(drive, s.f.driveID) || !inventory.MoveID(drive) || !inventory.MoveID(item) || !inventory.MoveETag(version) {
		return fmt.Errorf("shared file or missing conditional version: %w", inventory.ErrMoveUnsafe)
	}
	opts := s.f.newOptsCall(id, "DELETE", "")
	opts.NoResponse = true
	opts.ExtraHeaders = map[string]string{"If-Match": version}
	return s.f.pacer.Call(func() (bool, error) {
		if err := inventory.FreshMoveCheck(ctx); err != nil {
			return false, err
		}
		resp, err := s.f.srv.Call(ctx, &opts)
		if resp != nil {
			switch resp.StatusCode {
			case 404, 409, 412, 423:
				return false, fmt.Errorf("OneDrive refused removal (HTTP %d): %w", resp.StatusCode, inventory.ErrMoveUnsafe)
			case 204:
				return false, err
			}
		}
		if err == nil {
			return false, fmt.Errorf("unconfirmed OneDrive removal")
		}
		return retryMove(ctx, resp, err)
	})
}
