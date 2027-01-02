package libswipterm

import (
	"context"
	"net"
	"os"
	"sync"
	"time"

	E "github.com/sagernet/sing/common/exceptions"
	"github.com/sagernet/sing/common/logger"
	"github.com/swipt-automation/libcoredevice"
	"github.com/swipt-automation/libcoredevice/debugserver"
)

const (
	debugServerTimeout     = 10 * time.Second
	debugServerIdleTimeout = 30 * time.Second
)

type DebugServerConnection struct {
	device   *coredevice.Device
	access   sync.Mutex
	sessions int
	idle     *time.Timer
}

func ConnectDebugServer(ctx context.Context, deviceFD int32) (*DebugServerConnection, error) {
	file := os.NewFile(uintptr(deviceFD), "SwipDebug")
	conn, err := net.FileConn(file)
	_ = file.Close()
	if err != nil {
		return nil, E.Cause(err, "open the SwipDebug connection")
	}
	ctx, cancel := context.WithTimeout(ctx, debugServerTimeout)
	defer cancel()
	device, err := coredevice.ConnectProxy(ctx, conn, coredevice.TransportOptions{
		ClientName: "Swipterm",
		Logger:     logger.NOP(),
	})
	if err != nil {
		return nil, err
	}
	return &DebugServerConnection{device: device}, nil
}

type DebugMemoryRange struct {
	Start uint64
	End   uint64
}

type DebugSession struct {
	ended <-chan struct{}
	err   error
}

func (c *DebugServerConnection) PreparePages(ctx context.Context, process int32, ranges []DebugMemoryRange) error {
	ctx, cancel := context.WithTimeout(ctx, debugServerTimeout)
	defer cancel()
	c.access.Lock()
	if c.idle != nil {
		c.idle.Stop()
		c.idle = nil
	}
	c.sessions++
	c.access.Unlock()
	defer c.release()
	memory := make([]debugserver.MemoryRange, len(ranges))
	for i, r := range ranges {
		memory[i] = debugserver.MemoryRange{Start: r.Start, End: r.End}
	}
	return debugserver.EnableJIT(ctx, c.device, uint64(process), memory)
}

func (c *DebugServerConnection) AttachJIT(ctx context.Context, process int32) (*DebugSession, error) {
	ctx, cancel := context.WithTimeout(ctx, debugServerTimeout)
	defer cancel()
	c.access.Lock()
	if c.idle != nil {
		c.idle.Stop()
		c.idle = nil
	}
	c.sessions++
	c.access.Unlock()
	result, err := debugserver.AttachJIT(ctx, c.device, uint64(process))
	if err != nil {
		c.release()
		return nil, err
	}
	ended := make(chan struct{})
	session := &DebugSession{ended: ended}
	go func() {
		session.err = <-result
		c.release()
		close(ended)
	}()
	return session, nil
}

// Wait returns an error when the process may still be debugged by what this connection no longer reaches.
func (s *DebugSession) Wait(ctx context.Context) error {
	select {
	case <-s.ended:
		return s.err
	case <-ctx.Done():
		return ctx.Err()
	}
}

func (c *DebugServerConnection) release() {
	c.access.Lock()
	defer c.access.Unlock()
	c.sessions--
	if c.sessions != 0 || c.device.Closed() {
		return
	}
	var timer *time.Timer
	timer = time.AfterFunc(debugServerIdleTimeout, func() {
		c.access.Lock()
		defer c.access.Unlock()
		if c.idle == timer {
			c.device.Close()
		}
	})
	c.idle = timer
}

func (c *DebugServerConnection) Closed() bool {
	return c.device.Closed()
}

func (c *DebugServerConnection) Close() error {
	return c.device.Close()
}
