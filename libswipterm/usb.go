package libswipterm

import (
	"context"
	"errors"
	"net"
	"os"
	"slices"
	"strconv"
	"strings"
	"sync"
	"time"

	usbip "github.com/sagernet/sing-usbip"
	E "github.com/sagernet/sing/common/exceptions"
	M "github.com/sagernet/sing/common/metadata"

	"golang.org/x/sys/unix"
)

const (
	USBDefaultPort  = usbip.DefaultPort
	usbProbeTimeout = 5 * time.Second
)

type USB struct {
	ctx    context.Context
	cancel context.CancelFunc

	access  sync.Mutex
	handler USBHandler
	sources []*usbSource
}

type usbSource struct {
	address string
	options usbip.RemoteClientOptions
	ctx     context.Context
	cancel  context.CancelFunc
	client  *usbip.RemoteClient
}

type USBHandler interface {
	StatusChanged()
}

type USBStatus struct {
	servers []*USBServer
	devices []*USBDevice
}

type USBServer struct {
	Address   string
	Connected bool
	Error     string
}

type USBDevice struct {
	Source    string
	BusID     string
	VendorID  int32
	ProductID int32
	Serial    string
	Product   string
	Busy      bool
}

type USBFailure struct {
	Message            string
	DeviceInUse        bool
	LocalNetworkDenied bool
}

type USBConnection struct {
	Failure  *USBFailure
	FD       int32
	DeviceID int32
	Speed    int32
}

type usbUnixDialer struct {
	path string
}

func (d usbUnixDialer) DialContext(ctx context.Context, _ string, _ M.Socksaddr) (net.Conn, error) {
	var dialer net.Dialer
	return dialer.DialContext(ctx, "unix", d.path)
}

func (d usbUnixDialer) ListenPacket(context.Context, M.Socksaddr) (net.PacketConn, error) {
	return nil, os.ErrInvalid
}

func NewUSB() *USB {
	ctx, cancel := context.WithCancel(context.Background())
	return &USB{ctx: ctx, cancel: cancel}
}

func NormalizeUSBAddress(address string) (string, error) {
	return NormalizeUSBHostPort(address, 0)
}

func NormalizeUSBHostPort(host string, port int32) (string, error) {
	if name, service, err := net.SplitHostPort(host); err == nil {
		value, err := strconv.ParseUint(service, 10, 16)
		if err != nil || value == 0 {
			return "", E.New("invalid port: ", service)
		}
		host = name
		if port == 0 {
			port = int32(value)
		}
	}
	if port == 0 {
		port = usbip.DefaultPort
	}
	destination := M.ParseSocksaddrHostPort(host, uint16(port))
	if !destination.IsValid() || destination.IsDomain() && strings.ContainsAny(host, "[]:") {
		return "", E.New("invalid host: ", host)
	}
	return destination.String(), nil
}

func ProbeUSBServer(address string) *USBFailure {
	ctx, cancel := context.WithTimeout(context.Background(), usbProbeTimeout)
	defer cancel()
	err := usbip.ProbeServer(ctx, M.ParseSocksaddr(address))
	if err != nil {
		return newUSBFailure(err)
	}
	return nil
}

func (u *USB) SetHandler(handler USBHandler) {
	u.access.Lock()
	u.handler = handler
	u.access.Unlock()
}

func (u *USB) SetLocalSocket(path string) error {
	return u.addSource("", usbip.RemoteClientOptions{Dialer: usbUnixDialer{path}})
}

func (u *USB) AddServer(address string) error {
	return u.addSource(address, usbip.RemoteClientOptions{ServerAddress: M.ParseSocksaddr(address)})
}

func (u *USB) RemoveServer(address string) {
	u.access.Lock()
	index := slices.IndexFunc(u.sources, func(source *usbSource) bool { return source.address == address })
	if index < 0 {
		u.access.Unlock()
		return
	}
	source := u.sources[index]
	u.sources = slices.Delete(u.sources, index, index+1)
	u.access.Unlock()
	source.close()
	u.notify()
}

func (u *USB) ReconnectServer(address string) error {
	u.access.Lock()
	index := slices.IndexFunc(u.sources, func(source *usbSource) bool { return source.address == address })
	if index < 0 {
		u.access.Unlock()
		return nil
	}
	previous := u.sources[index]
	source, err := u.startSource(address, previous.options)
	if err != nil {
		u.access.Unlock()
		return err
	}
	u.sources[index] = source
	u.access.Unlock()
	previous.close()
	u.subscribe(source)
	return nil
}

func (u *USB) Status() *USBStatus {
	u.access.Lock()
	sources := slices.Clone(u.sources)
	u.access.Unlock()
	status := &USBStatus{}
	for _, source := range sources {
		snapshot := source.client.Snapshot()
		if source.address != "" {
			server := &USBServer{Address: source.address, Connected: snapshot.Connected}
			if snapshot.Err != nil {
				server.Error = snapshot.Err.Error()
			}
			status.servers = append(status.servers, server)
		}
		if !snapshot.Connected {
			continue
		}
		for _, device := range snapshot.Devices {
			if device.State == usbip.DeviceStateUnavailable {
				continue
			}
			status.devices = append(status.devices, &USBDevice{
				Source:    source.address,
				BusID:     device.BusID,
				VendorID:  int32(device.VendorID),
				ProductID: int32(device.ProductID),
				Serial:    device.Serial,
				Product:   device.Product,
				Busy:      device.State == usbip.DeviceStateAttached,
			})
		}
	}
	return status
}

func (u *USB) Open(source string, busID string) *USBConnection {
	u.access.Lock()
	index := slices.IndexFunc(u.sources, func(it *usbSource) bool { return it.address == source })
	var client *usbip.RemoteClient
	if index >= 0 {
		client = u.sources[index].client
	}
	u.access.Unlock()
	if client == nil {
		return &USBConnection{Failure: &USBFailure{Message: "server removed"}}
	}
	conn, info, err := client.Import(u.ctx, busID)
	if err != nil {
		return &USBConnection{Failure: newUSBFailure(err)}
	}
	defer conn.Close()
	file, err := conn.(interface{ File() (*os.File, error) }).File()
	if err != nil {
		return &USBConnection{Failure: newUSBFailure(err)}
	}
	defer file.Close()
	fd, err := unix.Dup(int(file.Fd()))
	if err != nil {
		return &USBConnection{Failure: newUSBFailure(err)}
	}
	unix.CloseOnExec(fd)
	return &USBConnection{FD: int32(fd), DeviceID: int32(info.DevID()), Speed: int32(info.Speed)}
}

func (u *USB) Close() {
	u.cancel()
	u.access.Lock()
	sources := u.sources
	u.sources = nil
	u.access.Unlock()
	for _, source := range sources {
		source.close()
	}
}

func (u *USB) addSource(address string, options usbip.RemoteClientOptions) error {
	source, err := u.startSource(address, options)
	if err != nil {
		return err
	}
	u.access.Lock()
	u.sources = append(u.sources, source)
	u.access.Unlock()
	u.subscribe(source)
	return nil
}

func (u *USB) startSource(address string, options usbip.RemoteClientOptions) (*usbSource, error) {
	ctx, cancel := context.WithCancel(u.ctx)
	client, err := usbip.NewRemoteClient(ctx, options)
	if err != nil {
		cancel()
		return nil, err
	}
	err = client.Start()
	if err != nil {
		cancel()
		return nil, err
	}
	return &usbSource{address: address, options: options, ctx: ctx, cancel: cancel, client: client}, nil
}

func (u *USB) subscribe(source *usbSource) {
	go source.client.SubscribeDevices(source.ctx, func(usbip.RemoteSnapshot) {
		u.notify()
	})
}

func (s *usbSource) close() {
	s.cancel()
	_ = s.client.Close()
}

func (u *USB) notify() {
	u.access.Lock()
	handler := u.handler
	u.access.Unlock()
	if handler != nil {
		handler.StatusChanged()
	}
}

func newUSBFailure(err error) *USBFailure {
	failure := &USBFailure{Message: err.Error()}
	var rejected *usbip.ImportRejectedError
	if errors.As(err, &rejected) {
		failure.DeviceInUse = rejected.Status == usbip.OpStatusDeviceBusy
	}
	failure.LocalNetworkDenied = errors.Is(err, unix.EHOSTUNREACH)
	return failure
}

func (s *USBStatus) ServerCount() int32 {
	return int32(len(s.servers))
}

func (s *USBStatus) Server(index int32) *USBServer {
	return s.servers[index]
}

func (s *USBStatus) DeviceCount() int32 {
	return int32(len(s.devices))
}

func (s *USBStatus) Device(index int32) *USBDevice {
	return s.devices[index]
}
