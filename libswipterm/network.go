package libswipterm

import (
	"errors"
	"net/netip"

	"github.com/sagernet/sing/common"
	"github.com/swipt-automation/SwiptermKit/internal/netstack"

	"golang.org/x/sys/unix"
)

type Network struct {
	stack *netstack.Stack
}

type PortMirror struct {
	mirror *netstack.PortMirror
}

type NetworkStatusHandler interface {
	StatusChanged()
}

type DeviceListener struct {
	UDP        bool
	Address    string
	Port       uint16
	DevicePort uint16
	PID        int32
	Name       string
	Session    bool
}

type NetworkPort struct {
	UDP       bool
	Port      uint16
	Forwarded bool
	Processes []NetworkProcess
	Bindings  []NetworkBinding
}

type NetworkProcess struct {
	Address string
	PID     int32
	Name    string
	Session bool
}

type NetworkBinding struct {
	Address      string
	Bound        bool
	AddressInUse bool
	Error        string
}

func CreateNetwork(blockDevicePairing bool) (*Network, error) {
	stack, err := netstack.New(blockDevicePairing)
	if err != nil {
		return nil, err
	}
	return &Network{stack: stack}, nil
}

func (n *Network) Handle() uint {
	return uint(n.stack.Handle())
}

func (n *Network) Mirror() *PortMirror {
	return &PortMirror{mirror: n.stack.Mirror()}
}

func (n *Network) Close() error {
	return n.stack.Close()
}

func NewDevicePortMirror() *PortMirror {
	return &PortMirror{mirror: netstack.NewDevicePortMirror()}
}

func (m *PortMirror) SetStatusHandler(handler NetworkStatusHandler) {
	go func() {
		for {
			select {
			case <-m.mirror.Done():
				return
			case <-m.mirror.Changed():
				handler.StatusChanged()
			}
		}
	}()
}

func (m *PortMirror) SetForwarding(udp bool, port uint16, enabled bool) {
	m.mirror.SetForwarding(udp, port, enabled)
}

func (m *PortMirror) SetListeners(listeners []DeviceListener) {
	m.mirror.SetListeners(common.Map(listeners, func(listener DeviceListener) netstack.DeviceListener {
		return netstack.DeviceListener{
			UDP:        listener.UDP,
			Address:    netip.AddrPortFrom(netip.MustParseAddr(listener.Address).Unmap(), listener.Port),
			DevicePort: listener.DevicePort,
			PID:        uint32(listener.PID),
			Name:       listener.Name,
			Session:    listener.Session,
		}
	}))
}

func (m *PortMirror) Status() []NetworkPort {
	return common.Map(m.mirror.Status(), func(port netstack.MirrorStatus) NetworkPort {
		return NetworkPort{
			UDP:       port.UDP,
			Port:      port.Port,
			Forwarded: port.Forwarded,
			Processes: common.Map(port.Processes, func(process netstack.MirrorProcess) NetworkProcess {
				return NetworkProcess{Address: process.Address.String(), PID: int32(process.PID), Name: process.Name, Session: process.Session}
			}),
			Bindings: common.Map(port.Bindings, newNetworkBinding),
		}
	})
}

func (m *PortMirror) Close() {
	m.mirror.Close()
}

func newNetworkBinding(binding netstack.MirrorBinding) NetworkBinding {
	result := NetworkBinding{
		Address:      binding.Address.String(),
		Bound:        binding.Bound,
		AddressInUse: errors.Is(binding.Err, unix.EADDRINUSE),
	}
	if binding.Err != nil {
		result.Error = binding.Err.Error()
	}
	return result
}
