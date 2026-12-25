package libswipterm

import (
	"context"
	"net"
	"os"

	"github.com/sagernet/sing/common"
	"github.com/swipt-automation/libcoredevice/debugserver"

	"golang.org/x/sys/unix"
)

type MemoryRange struct {
	Start uint64
	End   uint64
}

func EnableJIT(debugServerFD int32, process int32, memory []MemoryRange) error {
	fd, err := unix.Dup(int(debugServerFD))
	if err != nil {
		return err
	}
	file := os.NewFile(uintptr(fd), "debugserver")
	conn, err := net.FileConn(file)
	_ = file.Close()
	if err != nil {
		return err
	}
	defer conn.Close()
	return debugserver.EnableJIT(context.Background(), conn, int(process), common.Map(memory, func(it MemoryRange) debugserver.MemoryRange {
		return debugserver.MemoryRange(it)
	}))
}
