package drive

import (
	"context"
	"fmt"
	"path"
	"strings"

	"github.com/rclone/rclone/fs"
	inventory "github.com/rclone/rclone/lib/cloudnavinventory"
	drive "google.golang.org/api/drive/v3"
	"google.golang.org/api/googleapi"
)

type cloudNavGoogleMoves struct {
	f              *Fs
	identity, root string
	folders        inventory.MoveFolders
}

func (f *Fs) CloudNavMoveStore(ctx context.Context) (inventory.MoveStore, error) {
	if f.isTeamDrive || f.opt.SharedWithMe || f.opt.StarredOnly || f.opt.TrashedOnly {
		return nil, fmt.Errorf("unsupported Google move view")
	}
	f.pacer = inventory.MovePacer(ctx, "Google Drive", f.pacer)
	var value any
	err := f.pacer.Call(func() (bool, error) {
		var err error
		value, err = f.cloudNavIdentity(ctx)
		return f.shouldRetry(ctx, err)
	})
	if err != nil {
		return nil, err
	}
	identity := value.(map[string]string)
	root := identity["rootId"]
	// A second account could still have read access to a previously selected
	// root. Confirm the signed-in user's My Drive before accepting the binding.
	account, err := f.getRootID(ctx)
	if err != nil {
		return nil, err
	}
	if account != root {
		return nil, fmt.Errorf("Google move root is not the signed-in account root")
	}
	return &cloudNavGoogleMoves{f: f, identity: identity["identity"], root: root}, nil
}

func (s *cloudNavGoogleMoves) Identity() string { return s.identity }

func (s *cloudNavGoogleMoves) retry(ctx context.Context, err error) (bool, error) {
	if e, ok := err.(*googleapi.Error); ok {
		switch e.Code {
		case 404, 409, 412, 423:
			return false, fmt.Errorf("Google item unavailable or changed (HTTP %d): %w", e.Code, inventory.ErrMoveUnsafe)
		case 429:
			return true, inventory.MoveHTTPError(err, e.Code, e.Header.Get("Retry-After"))
		}
	}
	retry, err := s.f.shouldRetry(ctx, err)
	if e, ok := err.(*googleapi.Error); ok && retry {
		err = inventory.MoveHTTPError(err, e.Code, e.Header.Get("Retry-After"))
	}
	return retry, err
}

func (s *cloudNavGoogleMoves) get(ctx context.Context, id string) (*drive.File, error) {
	if !inventory.MoveID(id) {
		return nil, inventory.ErrMoveUnsafe
	}
	var info *drive.File
	err := s.f.pacer.Call(func() (bool, error) {
		var err error
		info, err = s.f.svc.Files.Get(id).Fields(s.f.getFileFields(ctx) + ",ownedByMe,shared,driveId").Context(ctx).Do()
		return s.retry(ctx, err)
	})
	if err != nil {
		return nil, err
	}
	if info == nil || info.Id == "" {
		return nil, fmt.Errorf("incomplete Google move response")
	}
	if info.Id != id || info.Trashed || info.DriveId != "" || isShortcut(info) || len(info.Parents) != 1 {
		return nil, fmt.Errorf("Google identity or parent changed: %w", inventory.ErrMoveUnsafe)
	}
	return info, nil
}

func (s *cloudNavGoogleMoves) Lookup(ctx context.Context, want inventory.MoveFile) (fs.Object, string, error) {
	info, err := s.get(ctx, want.ID)
	if err != nil {
		return nil, "", err
	}
	if info.Md5Checksum == "" || info.Version <= 0 || strings.HasPrefix(info.MimeType, "application/vnd.google-apps.") ||
		s.f.opt.Enc.ToStandardName(info.Name) != path.Base(want.Path) {
		return nil, "", fmt.Errorf("Google file name, type or version changed: %w", inventory.ErrMoveUnsafe)
	}
	err = s.folders.Check(s.root, info.Parents[0], path.Dir(want.Path), func(id string) (string, string, error) {
		folder, err := s.get(ctx, id)
		if err != nil {
			return "", "", err
		}
		if folder.MimeType != driveFolderType {
			return "", "", inventory.ErrMoveUnsafe
		}
		return folder.Parents[0], s.f.opt.Enc.ToStandardName(folder.Name), nil
	})
	if err != nil {
		return nil, "", err
	}
	// Numeric versions identify read receipts. Only a strong HTTP ETag for
	// an owned, unshared object can authorize the conditional trash operation.
	version := info.ServerResponse.Header.Get("ETag")
	if !inventory.MoveETag(version) || !info.OwnedByMe || info.Shared {
		version = fmt.Sprintf("read-only:%d", info.Version)
	}
	obj, err := s.f.newRegularObject(ctx, want.Path, info)
	return obj, version, err
}

func (s *cloudNavGoogleMoves) Trash(ctx context.Context, id, version string) error {
	if !inventory.MoveID(id) || !inventory.MoveETag(version) {
		return fmt.Errorf("shared Google file or no conditional version: %w", inventory.ErrMoveUnsafe)
	}
	return s.f.pacer.Call(func() (bool, error) {
		if err := inventory.FreshMoveCheck(ctx); err != nil {
			return false, err
		}
		request := s.f.svc.Files.Update(id, &drive.File{Trashed: true}).Fields("id,trashed").Context(ctx)
		request.Header().Set("If-Match", version)
		info, err := request.Do()
		if err != nil {
			return s.retry(ctx, err)
		}
		if info == nil || info.Id != id || !info.Trashed {
			return false, fmt.Errorf("unconfirmed Google trash operation")
		}
		return false, nil
	})
}
