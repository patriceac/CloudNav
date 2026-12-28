package cloudnavinventory

import (
	"context"
	"errors"
	"fmt"
	"net/http"
	"strconv"
	"sync"
	"sync/atomic"
	"time"

	"github.com/rclone/rclone/fs"
	"github.com/rclone/rclone/fs/fserrors"
	"github.com/rclone/rclone/lib/pacer"
)

// A move uses two independent provider sessions. Delays affect only the
// provider that requested them. Any delay invalidates in-flight removal checks.
type moveRun struct {
	generation atomic.Uint64
	report     func(map[string]any)
}
type runKey struct{}
type checkKey struct{}
type checkStamp struct {
	generation uint64
	start      time.Time
}

func WithMoveReports(ctx context.Context, report func(map[string]any)) context.Context {
	return context.WithValue(ctx, runKey{}, &moveRun{report: report})
}

var ErrMoveRecheck = fmt.Errorf("provider wait interrupted the final check: %w", ErrMoveUnsafe)

func BeginMoveCheck(ctx context.Context) context.Context {
	if run, ok := ctx.Value(runKey{}).(*moveRun); ok {
		return context.WithValue(ctx, checkKey{}, checkStamp{run.generation.Load(), time.Now()})
	}
	return ctx
}

// Called inside the paced mutation, after any wait, before sending If-Match.
func FreshMoveCheck(ctx context.Context) error {
	if stamp, ok := ctx.Value(checkKey{}).(checkStamp); ok {
		if time.Since(stamp.start) > 10*time.Second || ctx.Value(runKey{}).(*moveRun).generation.Load() != stamp.generation {
			return ErrMoveRecheck
		}
	}
	return ctx.Err()
}

type moveHTTPError struct {
	error
	status int
	after  string
}

func (e *moveHTTPError) Unwrap() error { return e.error }
func MoveHTTPError(err error, status int, after string) error {
	return &moveHTTPError{err, status, after}
}

// Keep the backend's normal request spacing. Retry-After is a single deadline,
// never the basis of an exponentially decaying delay on subsequent successes.
type movePacing struct{ pacer.Calculator }

func (m movePacing) Calculate(s pacer.State) time.Duration {
	s.LastError = nil
	s.ConsecutiveRetries = 0
	return m.Calculator.Calculate(s)
}

type moveGate struct {
	mu          sync.Mutex
	until, next time.Time
}

func (g *moveGate) wait(ctx context.Context) error {
	for {
		g.mu.Lock()
		now := time.Now()
		due := g.until
		if g.next.After(due) {
			due = g.next
		}
		if !now.Before(due) {
			// Avoid releasing eight waiting requests simultaneously after a throttle.
			if now.Sub(g.until) < 30*time.Second {
				g.next = now.Add(75 * time.Millisecond)
			}
			g.mu.Unlock()
			return ctx.Err()
		}
		g.mu.Unlock()
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-time.After(due.Sub(now)):
		}
	}
}

func moveRetryDelay(err error, try int) (int, time.Duration) {
	var status int
	delay, _ := pacer.IsRetryAfter(err)
	var e *moveHTTPError
	if errors.As(err, &e) {
		status = e.status
		if n, err := strconv.ParseUint(e.after, 10, 32); err == nil {
			delay = time.Duration(n) * time.Second
		} else if date, err := http.ParseTime(e.after); err == nil {
			delay = time.Until(date)
		}
	}
	if delay <= 0 {
		delay = time.Second << min(try-1, 3)
	}
	return status, delay
}

// The default pacer schedules the next token before it has seen the response.
// Check the current deadline again at dispatch, including on the very first retry.
func MovePacer(ctx context.Context, provider string, base *fs.Pacer) *fs.Pacer {
	var gate moveGate
	var calc pacer.Calculator
	base.ModifyCalculator(func(c pacer.Calculator) { calc = c })
	ci := fs.GetConfig(ctx)
	run, _ := ctx.Value(runKey{}).(*moveRun)
	invoke := func(try, tries int, call pacer.Paced) (bool, error) {
		if err := gate.wait(ctx); err != nil {
			return false, err
		}
		start := time.Now()
		retry, err := call()
		if elapsed := time.Since(start); elapsed >= 5*time.Second && run != nil && run.report != nil {
			run.report(map[string]any{"msg": "SlowMoveRequest", "level": "info", "provider": provider,
				"time": time.Now().UTC().Format(time.RFC3339Nano), "elapsedMs": elapsed.Milliseconds(), "attempt": try, "success": err == nil})
		}
		if !retry {
			return false, err
		}
		status, delay := moveRetryDelay(err, try)
		if delay > 5*time.Minute {
			return false, fserrors.FatalError(fmt.Errorf("%s requested a %s wait, move batch stopped: %w", provider, delay, err))
		}
		gate.mu.Lock()
		now := time.Now()
		until := now.Add(delay)
		if until.After(gate.until) {
			gate.until = until
			if run != nil {
				run.generation.Add(1)
				if run.report != nil && try < tries {
					run.report(map[string]any{"msg": "MoveRetry", "level": "warning", "provider": provider, "status": status,
						"retrySeconds": int64((delay + time.Second - 1) / time.Second), "attempt": try, "time": now.UTC().Format(time.RFC3339Nano)})
				}
			}
		}
		gate.mu.Unlock()
		return true, fserrors.RetryError(err)
	}
	return &fs.Pacer{Pacer: pacer.New(pacer.CalculatorOption(movePacing{calc}), pacer.InvokerOption(invoke),
		pacer.RetriesOption(max(ci.LowLevelRetries, 1)), pacer.MaxConnectionsOption(max(ci.MaxConnections, 0)))}
}
