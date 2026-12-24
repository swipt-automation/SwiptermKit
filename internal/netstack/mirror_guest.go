package netstack

import (
	"context"
	"net"
	"net/netip"
	"os"

	E "github.com/sagernet/sing/common/exceptions"

	"golang.org/x/sys/unix"
)

func (s *Stack) resolve(udp bool, port uint16, listeners map[netip.Addr]guestOwner) (inet4 mirrorBinding, inet6 mirrorBinding) {
	inet4Loopback, inet6Loopback := netip.AddrFrom4([4]byte{127, 0, 0, 1}), netip.IPv6Loopback()
	_, hasInet4 := listeners[netip.IPv4Unspecified()]
	_, hasInet6 := listeners[netip.IPv6Unspecified()]
	_, hasInet4Loopback := listeners[inet4Loopback]
	_, hasInet6Loopback := listeners[inet6Loopback]
	switch {
	case hasInet4, hasInet6 && udp:
		inet4 = mirrorBinding{bind: netip.IPv4Unspecified(), target: netip.AddrPortFrom(inet4Guest, port)}
	case hasInet6:
		inet4 = mirrorBinding{bind: netip.IPv4Unspecified(), target: netip.AddrPortFrom(inet6Guest, port)}
	case hasInet4Loopback:
		inet4 = mirrorBinding{bind: inet4Loopback, target: netip.AddrPortFrom(inet4Loopback, port), bridge: true}
	}
	switch {
	case hasInet6:
		inet6 = mirrorBinding{bind: netip.IPv6Unspecified(), target: netip.AddrPortFrom(inet6Guest, port)}
	case hasInet6Loopback:
		inet6 = mirrorBinding{bind: inet6Loopback, target: netip.AddrPortFrom(inet6Loopback, port), bridge: true}
	}
	return
}

func (s *Stack) connect(conn *net.TCPConn, binding *mirrorBinding) {
	if binding.bridge {
		s.bridge(conn, binding.target)
		return
	}
	source := inet4Gateway
	if binding.target.Addr().Is6() {
		source = inet6Gateway
	}
	ctx, cancel := context.WithTimeout(s.ctx, tcpConnectTimeout)
	goConn, err := s.stack.DialTCP(ctx, source, binding.target)
	cancel()
	if err != nil {
		conn.Close()
		return
	}
	spliceConnection(goConn, conn, nil)
}

func (s *Stack) bridge(conn *net.TCPConn, target netip.AddrPort) {
	raw, err := conn.SyscallConn()
	if err != nil {
		conn.Close()
		return
	}
	fd := -1
	var dupErr error
	err = raw.Control(func(descriptor uintptr) {
		fd, dupErr = unix.FcntlInt(descriptor, unix.F_DUPFD_CLOEXEC, 0)
	})
	conn.Close()
	if E.Errors(err, dupErr) != nil {
		return
	}
	if s.network.Bridge(false, target.Addr().Is6(), fd, target.Port()) != nil {
		unix.Close(fd)
	}
}

func (s *Stack) openBridge(target netip.AddrPort) (packetStream, error) {
	pair, err := unix.Socketpair(unix.AF_UNIX, unix.SOCK_STREAM, 0)
	if err != nil {
		return nil, err
	}
	unix.CloseOnExec(pair[0])
	unix.CloseOnExec(pair[1])
	file := os.NewFile(uintptr(pair[0]), "swipterm-udp-mirror")
	conn, err := net.FileConn(file)
	file.Close()
	if err != nil {
		unix.Close(pair[1])
		return nil, err
	}
	err = s.network.Bridge(true, target.Addr().Is6(), pair[1], target.Port())
	if err != nil {
		unix.Close(pair[1])
		conn.Close()
		return nil, err
	}
	return newFramedStream(conn), nil
}

func (s *Stack) openSession(source netip.AddrPort) {
	s.stack.OpenUDPSession(source)
}
