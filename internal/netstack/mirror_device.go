package netstack

import (
	"context"
	"net"
	"net/netip"

	"github.com/sagernet/sing/common/bufio"
	N "github.com/sagernet/sing/common/network"
)

// DeviceListener is a port of a program that runs on the device's own kernel, which knows it as DevicePort.
type DeviceListener struct {
	UDP        bool
	Address    netip.AddrPort
	DevicePort uint16
	PID        uint32
	Name       string
	Session    bool
}

type deviceBackend struct {
	ctx context.Context
}

type datagramStream struct {
	*net.UDPConn
	buffer []byte
}

func (s *datagramStream) readPacket() ([]byte, error) {
	n, err := s.Read(s.buffer)
	return s.buffer[:n], err
}

func (s *datagramStream) writePacket(payload []byte) error {
	_, err := s.Write(payload)
	return err
}

func NewDevicePortMirror() *PortMirror {
	backend := &deviceBackend{}
	m := newPortMirror(context.Background(), backend)
	backend.ctx = m.ctx
	return m
}

func (m *PortMirror) SetListeners(listeners []DeviceListener) {
	m.access.Lock()
	defer m.access.Unlock()
	if m.closed {
		return
	}
	ports := make(map[mirrorKey]struct{})
	for listener := range m.guest {
		ports[mirrorKey{udp: listener.udp, port: listener.address.Port()}] = struct{}{}
	}
	clear(m.guest)
	for _, listener := range listeners {
		m.guest[guestListener{udp: listener.UDP, address: listener.Address}] = guestOwner{
			pid:        listener.PID,
			name:       listener.Name,
			session:    listener.Session,
			devicePort: listener.DevicePort,
		}
		ports[mirrorKey{udp: listener.UDP, port: listener.Address.Port()}] = struct{}{}
	}
	for port := range ports {
		m.reconcileLocked(port.udp, port.port)
	}
	m.notifyLocked()
}

func (d *deviceBackend) resolve(_ bool, _ uint16, listeners map[netip.Addr]guestOwner) (inet4 mirrorBinding, inet6 mirrorBinding) {
	for address, owner := range listeners {
		target := address
		if address.IsUnspecified() {
			target = netip.IPv6Loopback()
			if address.Is4() {
				target = netip.AddrFrom4([4]byte{127, 0, 0, 1})
			}
		}
		binding := mirrorBinding{bind: address, target: netip.AddrPortFrom(target, owner.devicePort), bridge: true}
		family := &inet6
		if address.Is4() {
			family = &inet4
		}
		if isWider(address, family.bind) {
			*family = binding
		}
	}
	if inet6.bind == netip.IPv6Unspecified() && inet4.bind != netip.IPv4Unspecified() {
		inet4 = mirrorBinding{bind: netip.IPv4Unspecified(), target: inet6.target, bridge: true}
	}
	return
}

func isWider(address netip.Addr, current netip.Addr) bool {
	switch {
	case !current.IsValid():
		return true
	case address.IsUnspecified() || current.IsUnspecified():
		return address.IsUnspecified()
	case address.IsLoopback() != current.IsLoopback():
		return current.IsLoopback()
	default:
		return address.Less(current)
	}
}

func (d *deviceBackend) connect(conn *net.TCPConn, binding *mirrorBinding) {
	dialer := net.Dialer{Timeout: tcpConnectTimeout}
	remote, err := dialer.DialContext(d.ctx, N.NetworkTCP, binding.target.String())
	if err != nil {
		conn.Close()
		return
	}
	bufio.CopyConn(d.ctx, conn, remote)
}

func (d *deviceBackend) openBridge(target netip.AddrPort) (packetStream, error) {
	conn, err := net.DialUDP(N.NetworkUDP, nil, net.UDPAddrFromAddrPort(target))
	if err != nil {
		return nil, err
	}
	err = conn.SetWriteBuffer(udpSendBuffer)
	if err != nil {
		conn.Close()
		return nil, err
	}
	return &datagramStream{UDPConn: conn, buffer: make([]byte, udpPayloadSize)}, nil
}

func (d *deviceBackend) openSession(netip.AddrPort) {
}
