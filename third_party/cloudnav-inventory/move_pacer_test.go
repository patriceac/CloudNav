package cloudnavinventory

import (
	"context"
	"fmt"
	"testing"
	"testing/synctest"
	"time"

	"github.com/rclone/rclone/fs"
	"github.com/rclone/rclone/lib/pacer"
)

func TestCloudNavMoveRetryDeadline(t *testing.T) {
	// Reproduce the upstream timer behaviour under deterministic virtual time.
	// One 429, a successful retry and twenty subsequent healthy calls.
	for _, fixed := range []bool{false, true} {
		synctest.Test(t, func(t *testing.T) {
			defer time.Sleep(time.Second) // Let the last upstream token timer finish in virtual time.
			ctx, ci := fs.AddConfig(context.Background())
			ci.LowLevelRetries = 4
			var events []map[string]any
			ctx = WithMoveReports(ctx, func(event map[string]any) { events = append(events, event) })
			stamp := BeginMoveCheck(ctx)
			p := fs.NewPacer(ctx, pacer.NewDefault(pacer.MinSleep(10*time.Millisecond)))
			if fixed {
				p = MovePacer(ctx, "OneDrive", p)
			}
			start := time.Now()
			var retryAt time.Duration
			attempts := 0
			err := p.Call(func() (bool, error) {
				attempts++
				if attempts == 1 {
					e := pacer.RetryAfterError(fmt.Errorf("busy"), 10*time.Second)
					return true, MoveHTTPError(e, 429, "10")
				}
				retryAt = time.Since(start)
				return false, nil
			})
			if err != nil || attempts != 2 {
				t.Fatal(attempts, err)
			}
			for range 20 {
				if err := p.Call(func() (bool, error) { return false, nil }); err != nil {
					t.Fatal(err)
				}
			}
			total := time.Since(start)
			t.Logf("move pacing=%t: first retry %s, sequence %s", fixed, retryAt, total)
			if !fixed {
				if retryAt >= time.Second || total < 39*time.Second {
					t.Fatal("baseline no longer reproduces extra delay")
				}
				return
			}
			if retryAt < 10*time.Second || total > 12*time.Second || len(events) != 1 || events[0]["status"] != 429 || events[0]["retrySeconds"] != int64(10) {
				t.Fatal(retryAt, total, events)
			}
			if FreshMoveCheck(stamp) != ErrMoveRecheck || FreshMoveCheck(BeginMoveCheck(ctx)) != nil {
				t.Fatal("stale authorization after throttle")
			}
		})
	}
}
