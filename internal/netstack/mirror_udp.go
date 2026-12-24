package netstack

import (
	"bufio"
	"context"
	"encoding/binary"
	"errors"
	"io"
	"net"
	"net/netip"
	"os"
	"sync"
	"sync/atomic"
	"time"

	"github.com/sagernet/sing/common/buf"
)

const (
	udpPayloadSize     = 65535
	udpFrameHeaderSize = 2
	udpBridgeSessions  = 1024
	udpBridgeBacklog   = 64
)

type udpOutbound struct {
	socket *spliceSocket
	port   uint16
}

type udpMirror struct {
	socket   *spliceSocket
	source   netip.AddrPort
	attached bool
}

func (u *udpMirror) rebind(binding mirrorBinding) bool {
	return !binding.bridge && binding.target == u.source
}

func (u *udpMirror) Close() error {
	return u.socket.Close()
}

type udpBridge struct {
	mirror   *PortMirror
	conn     *net.UDPConn
	binding  atomic.Pointer[mirrorBinding]
	access   sync.Mutex
	closed   bool
	sessions map[netip.AddrPort]*udpBridgeSession
}

type udpBridgeSession struct {
	owner  *udpBridge
	peer   netip.AddrPort
	active atomic.Int64
	queue  chan *buf.Buffer
	ctx    context.Context
	cancel context.CancelFunc
}

type packetStream interface {
	io.Closer
	SetReadDeadline(deadline time.Time) error
	readPacket() ([]byte, error)
	writePacket(payload []byte) error
}

type framedStream struct {
	net.Conn
	reader *bufio.Reader
	unread int
}

func newFramedStream(conn net.Conn) *framedStream {
	return &framedStream{Conn: conn, reader: bufio.NewReaderSize(conn, udpFrameHeaderSize+udpPayloadSize)}
}

func (s *framedStream) readPacket() ([]byte, error) {
	s.reader.Discard(s.unread)
	s.unread = 0
	frame, err := s.reader.Peek(udpFrameHeaderSize)
	if err != nil {
		return nil, err
	}
	frame, err = s.reader.Peek(udpFrameHeaderSize + int(binary.BigEndian.Uint16(frame)))
	if err != nil {
		return nil, err
	}
	s.unread = len(frame)
	return frame[udpFrameHeaderSize:], nil
}

func (s *framedStream) writePacket(payload []byte) error {
	header := binary.BigEndian.AppendUint16(nil, uint16(len(payload)))
	buffers := net.Buffers{header, payload}
	_, err := buffers.WriteTo(s.Conn)
	return err
}

func (m *PortMirror) listenUDP(key mirrorKey, binding mirrorBinding) (mirrorHost, error) {
	network := "udp4"
	if key.inet6 {
		network = "udp6"
	}
	conn, err := net.ListenUDP(network, net.UDPAddrFromAddrPort(netip.AddrPortFrom(binding.bind, key.port)))
	if err != nil {
		return nil, err
	}
	err = conn.SetWriteBuffer(udpSendBuffer)
	if err != nil {
		conn.Close()
		return nil, err
	}
	if !binding.bridge {
		outbound, loaded := m.outbound[binding.target]
		if loaded {
			outbound.socket.Close()
		} else {
			m.backend.openSession(binding.target)
		}
		return &udpMirror{socket: &spliceSocket{conn: conn}, source: binding.target}, nil
	}
	entry := &udpBridge{mirror: m, conn: conn, sessions: make(map[netip.AddrPort]*udpBridgeSession)}
	entry.binding.Store(&binding)
	generation := m.generation
	m.workers.Go(func() {
		entry.loopRead(generation)
	})
	return entry, nil
}

func (u *udpBridge) rebind(binding mirrorBinding) bool {
	current := u.binding.Load()
	if !binding.bridge || current.bind != binding.bind {
		return false
	}
	if *current != binding {
		u.binding.Store(&binding)
		u.mirror.workers.Go(func() {
			u.reset(false)
		})
	}
	return true
}

func (u *udpBridge) Close() error {
	return u.conn.Close()
}

func (u *udpBridge) reset(closed bool) {
	u.access.Lock()
	sessions := u.sessions
	u.sessions = make(map[netip.AddrPort]*udpBridgeSession)
	u.closed = closed
	u.access.Unlock()
	for _, session := range sessions {
		session.cancel()
	}
}

func (u *udpBridge) loopRead(generation uint64) {
	defer u.reset(true)
	buffer := make([]byte, udpPayloadSize)
	for {
		n, peer, err := u.conn.ReadFromUDPAddrPort(buffer)
		if err != nil {
			if !errors.Is(err, net.ErrClosed) {
				time.Sleep(50 * time.Millisecond)
				u.mirror.recover(generation)
			}
			return
		}
		session := u.session(peer)
		if session != nil {
			session.deliver(buffer[:n])
		}
	}
}

func (u *udpBridge) session(peer netip.AddrPort) *udpBridgeSession {
	u.access.Lock()
	defer u.access.Unlock()
	session := u.sessions[peer]
	if session != nil || u.closed {
		return session
	}
	if len(u.sessions) >= udpBridgeSessions {
		var idle *udpBridgeSession
		for _, candidate := range u.sessions {
			if idle == nil || candidate.active.Load() < idle.active.Load() {
				idle = candidate
			}
		}
		delete(u.sessions, idle.peer)
		idle.cancel()
	}
	ctx, cancel := context.WithCancel(u.mirror.ctx)
	session = &udpBridgeSession{
		owner:  u,
		peer:   peer,
		queue:  make(chan *buf.Buffer, udpBridgeBacklog),
		ctx:    ctx,
		cancel: cancel,
	}
	session.active.Store(time.Now().UnixNano())
	target := u.binding.Load().target
	u.mirror.workers.Go(func() {
		session.loopBridge(target)
	})
	u.sessions[peer] = session
	return session
}

func (u *udpBridge) release(session *udpBridgeSession) {
	u.access.Lock()
	if u.sessions[session.peer] == session {
		delete(u.sessions, session.peer)
	}
	u.access.Unlock()
	session.cancel()
}

func (s *udpBridgeSession) deliver(payload []byte) {
	s.active.Store(time.Now().UnixNano())
	packet := buf.NewSize(len(payload))
	packet.Write(payload)
	select {
	case s.queue <- packet:
	default:
		packet.Release()
	}
}

func (s *udpBridgeSession) extend(stream packetStream) bool {
	expiry := time.Unix(0, s.active.Load()).Add(udpTimeout)
	if !time.Now().Before(expiry) {
		return false
	}
	return stream.SetReadDeadline(expiry) == nil
}

func (s *udpBridgeSession) loopBridge(target netip.AddrPort) {
	defer s.owner.release(s)
	stream, err := s.owner.mirror.backend.openBridge(target)
	if err != nil {
		return
	}
	context.AfterFunc(s.ctx, func() {
		stream.Close()
	})
	s.owner.mirror.workers.Go(func() {
		for {
			select {
			case packet := <-s.queue:
				err := stream.writePacket(packet.Bytes())
				packet.Release()
				if err != nil {
					s.cancel()
					return
				}
			case <-s.ctx.Done():
				return
			}
		}
	})
	s.extend(stream)
	for {
		payload, err := stream.readPacket()
		if err != nil {
			if errors.Is(err, os.ErrDeadlineExceeded) && s.extend(stream) {
				continue
			}
			return
		}
		s.active.Store(time.Now().UnixNano())
		s.owner.conn.WriteToUDPAddrPort(payload, s.peer)
	}
}
