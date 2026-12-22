package vmm

/*
#cgo CFLAGS: -std=gnu2x -I${SRCDIR}/../../VMM/host
#cgo ios,!iossimulator LDFLAGS: ${SRCDIR}/../../build/iphoneos/libvmm.a
#cgo iossimulator LDFLAGS: ${SRCDIR}/../../build/iphonesimulator/libvmm.a
#cgo macos LDFLAGS: ${SRCDIR}/../../build/macosx/libvmm.a
#cgo darwin,!ios,!macos LDFLAGS: ${SRCDIR}/../../build/macosx/libvmm.a
#cgo LDFLAGS: -larchive -lz
#include "network.h"
*/
import "C"

import (
	"bytes"
	"net"
	"net/netip"
	"os"
	"runtime"
	"syscall"
	"unsafe"

	E "github.com/sagernet/sing/common/exceptions"

	"golang.org/x/sys/unix"
)

const (
	MTU        = C.SWIPTERM_NETWORK_MTU
	HeaderSize = C.SWIPTERM_NETWORK_HEADER_SIZE

	FeatureGuestChecksum = uint64(C.SWIPTERM_NETWORK_F_GUEST_CSUM)
	FeatureGuestTSO4     = uint64(C.SWIPTERM_NETWORK_F_GUEST_TSO4)
	FeatureGuestTSO6     = uint64(C.SWIPTERM_NETWORK_F_GUEST_TSO6)
	FeatureGuestUSO4     = uint64(C.SWIPTERM_NETWORK_F_GUEST_USO4)
	FeatureGuestUSO6     = uint64(C.SWIPTERM_NETWORK_F_GUEST_USO6)
)

type Listener struct {
	UDP     bool
	Address netip.AddrPort
	Added   bool
	PID     uint32
	Name    string
	Session bool
}

type Network struct {
	handle *C.swipterm_network
	wake   *os.File
}

func NewNetwork() (*Network, error) {
	handle, err := C.swipterm_network_create()
	if handle == nil {
		return nil, E.Cause(err, "create network")
	}
	fd, err := unix.Dup(int(C.swipterm_network_wake_fd(handle, C.SWIPTERM_NETWORK_WAKE_EVENT)))
	if err != nil {
		C.swipterm_network_release(handle)
		return nil, E.Cause(err, "duplicate network wake descriptor")
	}
	unix.CloseOnExec(fd)
	return &Network{
		handle: handle,
		wake:   os.NewFile(uintptr(fd), "swipterm-network"),
	}, nil
}

func (n *Network) Handle() uintptr {
	return uintptr(unsafe.Pointer(n.handle))
}

func (n *Network) Wait() error {
	var buffer [64]byte
	_, err := n.wake.Read(buffer[:])
	return err
}

func (n *Network) ReadableEventDescriptor() int {
	return int(C.swipterm_network_wake_fd(n.handle, C.SWIPTERM_NETWORK_WAKE_TX))
}

func (n *Network) WritableEventDescriptor() int {
	return int(C.swipterm_network_wake_fd(n.handle, C.SWIPTERM_NETWORK_WAKE_RX))
}

func (n *Network) ReadFrames(buffer []byte, lengths []uint32) (int, bool, error) {
	var drained C.bool
	count := int(C.swipterm_network_read_frames(
		n.handle,
		(*C.uint8_t)(unsafe.Pointer(unsafe.SliceData(buffer))),
		C.size_t(len(buffer)),
		(*C.uint32_t)(unsafe.Pointer(unsafe.SliceData(lengths))),
		C.size_t(len(lengths)),
		&drained,
	))
	return count, bool(drained), nil
}

func (n *Network) WriteFrames(frames []net.Buffers) (int, error) {
	const (
		maxBatchFrames = 64
		maxBatchIovecs = 512
	)
	var (
		stackIovs [maxBatchIovecs]C.struct_iovec
		counts    [maxBatchFrames]C.uint32_t
		pinner    runtime.Pinner
	)
	totalWritten := 0
	for totalWritten < len(frames) {
		iovs := stackIovs[:]
		iovUsed := 0
		frameN := 0
		for _, frame := range frames[totalWritten:] {
			segCount := 0
			for _, segment := range frame {
				if len(segment) > 0 {
					segCount++
				}
			}
			if frameN == maxBatchFrames || (frameN > 0 && iovUsed+segCount > len(iovs)) {
				break
			}
			if iovUsed+segCount > len(iovs) {
				iovs = make([]C.struct_iovec, segCount)
			}
			for _, segment := range frame {
				if len(segment) == 0 {
					continue
				}
				ptr := unsafe.SliceData(segment)
				pinner.Pin(ptr)
				iovs[iovUsed] = C.struct_iovec{
					iov_base: unsafe.Pointer(ptr),
					iov_len:  C.size_t(len(segment)),
				}
				iovUsed++
			}
			counts[frameN] = C.uint32_t(segCount)
			frameN++
		}
		if frameN == 0 {
			break
		}
		written := int(C.swipterm_network_write_frames(n.handle, &iovs[0], &counts[0], C.size_t(frameN)))
		clear(iovs[:iovUsed])
		pinner.Unpin()
		totalWritten += written
		if written < frameN {
			break
		}
	}
	return totalWritten, nil
}

func (n *Network) Features() uint64 {
	return uint64(C.swipterm_network_features(n.handle))
}

func (n *Network) TakeListeners(listeners []Listener) ([]Listener, bool) {
	var (
		raw   [64]C.swipterm_network_listener
		reset C.bool
	)
	count := int(C.swipterm_network_take_listeners(n.handle, &raw[0], C.size_t(len(raw)), &reset))
	for _, entry := range raw[:count] {
		port := uint16(entry.port)
		var address netip.Addr
		if entry.family == 6 {
			address = netip.AddrFrom16(*(*[16]byte)(unsafe.Pointer(&entry.address)))
		} else {
			address = netip.AddrFrom4(*(*[4]byte)(unsafe.Pointer(&entry.address)))
		}
		name := unsafe.Slice((*byte)(unsafe.Pointer(&entry.name[0])), len(entry.name))
		if index := bytes.IndexByte(name, 0); index >= 0 {
			name = name[:index]
		}
		listeners = append(listeners, Listener{
			UDP:     entry.protocol == C.SWIPTERM_NETWORK_LISTENER_UDP,
			Address: netip.AddrPortFrom(address, port),
			Added:   entry.action == C.SWIPTERM_NETWORK_LISTENER_ADDED,
			PID:     uint32(entry.pid),
			Name:    string(name),
			Session: bool(entry.session),
		})
	}
	return listeners, bool(reset)
}

type DNSConn struct {
	UDP  bool
	File *os.File
}

func (n *Network) TakeDNS(conns []DNSConn) []DNSConn {
	var raw [16]C.swipterm_network_dns
	count := int(C.swipterm_network_take_dns(n.handle, &raw[0], C.size_t(len(raw))))
	for _, entry := range raw[:count] {
		conns = append(conns, DNSConn{UDP: bool(entry.udp), File: os.NewFile(uintptr(entry.fd), "dns")})
	}
	return conns
}

func (n *Network) Bridge(udp bool, inet6 bool, fd int, port uint16) error {
	rc := C.swipterm_network_bridge(n.handle, C.bool(udp), C.bool(inet6), C.int(fd), C.uint16_t(port))
	if rc < 0 {
		return syscall.Errno(-rc)
	}
	return nil
}

func (n *Network) CloseWakes() {
	n.wake.Close()
}

func (n *Network) Release() {
	C.swipterm_network_release(n.handle)
}

func (n *Network) Close() {
	n.CloseWakes()
	n.Release()
}
