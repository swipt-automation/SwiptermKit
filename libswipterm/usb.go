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
	USBDefaultPort  uint16 = usbip.DefaultPort
	usbProbeTimeout        = 5 * time.Second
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
	Servers []USBServer
	Devices []USBDevice
}

type USBServer struct {
	Address   string
	Connected bool
	Error     string
}

type USBDevice struct {
	Source    string
	BusID     string
	VendorID  uint16
	ProductID uint16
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
	DeviceID uint32
	Speed    uint32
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

func NormalizeUSBHostPort(host string, port uint16) (string, error) {
	if name, service, err := net.SplitHostPort(host); err == nil {
		value, err := strconv.ParseUint(service, 10, 16)
		if err != nil || value == 0 {
			return "", E.New("invalid port: ", service)
		}
		host = name
		if port == 0 {
			port = uint16(value)
		}
	}
	if port == 0 {
		port = usbip.DefaultPort
	}
	destination := M.ParseSocksaddrHostPort(host, port)
	if !destination.IsValid() || destination.IsDomain() && strings.ContainsAny(host, "[]:") {
		return "", E.New("invalid host: ", host)
	}
	return destination.String(), nil
}

func ProbeUSBServer(ctx context.Context, address string) (*USBFailure, error) {
	probeCtx, cancel := context.WithTimeout(ctx, usbProbeTimeout)
	defer cancel()
	err := usbip.ProbeServer(probeCtx, M.ParseSocksaddr(address))
	if err == nil || ctx.Err() != nil {
		return nil, ctx.Err()
	}
	return newUSBFailure(err), nil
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

func (u *USB) Status() USBStatus {
	u.access.Lock()
	sources := slices.Clone(u.sources)
	u.access.Unlock()
	var status USBStatus
	for _, source := range sources {
		snapshot := source.client.Snapshot()
		if source.address != "" {
			server := USBServer{Address: source.address, Connected: snapshot.Connected}
			if snapshot.Err != nil {
				server.Error = snapshot.Err.Error()
			}
			status.Servers = append(status.Servers, server)
		}
		if !snapshot.Connected {
			continue
		}
		for _, device := range snapshot.Devices {
			if device.State == usbip.DeviceStateUnavailable {
				continue
			}
			status.Devices = append(status.Devices, USBDevice{
				Source:    source.address,
				BusID:     device.BusID,
				VendorID:  device.VendorID,
				ProductID: device.ProductID,
				Serial:    device.Serial,
				Product:   device.Product,
				Busy:      device.State == usbip.DeviceStateAttached,
			})
		}
	}
	return status
}

func (u *USB) Open(ctx context.Context, source string, busID string, vendorID uint16, productID uint16) (*USBConnection, error) {
	u.access.Lock()
	index := slices.IndexFunc(u.sources, func(it *usbSource) bool { return it.address == source })
	var client *usbip.RemoteClient
	if index >= 0 {
		client = u.sources[index].client
	}
	u.access.Unlock()
	if client == nil {
		return nil, E.New("server removed")
	}
	conn, info, err := client.Import(ctx, busID)
	if err != nil {
		if ctx.Err() != nil {
			return nil, ctx.Err()
		}
		return &USBConnection{Failure: newUSBFailure(err)}, nil
	}
	defer conn.Close()
	if info.IDVendor != vendorID || info.IDProduct != productID {
		return &USBConnection{Failure: newUSBFailure(&usbip.ImportRejectedError{BusID: busID, Status: usbip.OpStatusNoDevice})}, nil
	}
	file, err := conn.(interface{ File() (*os.File, error) }).File()
	if err != nil {
		return nil, err
	}
	defer file.Close()
	fd, err := unix.Dup(int(file.Fd()))
	if err != nil {
		return nil, err
	}
	unix.CloseOnExec(fd)
	return &USBConnection{FD: int32(fd), DeviceID: info.DevID(), Speed: info.Speed}, nil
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
	if rejected, ok := errors.AsType[*usbip.ImportRejectedError](err); ok {
		failure.DeviceInUse = rejected.Status == usbip.OpStatusDeviceBusy
	}
	failure.LocalNetworkDenied = errors.Is(err, unix.EHOSTUNREACH)
	return failure
}
