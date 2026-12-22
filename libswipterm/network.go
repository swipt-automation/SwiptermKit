package libswipterm

import (
	"errors"

	"github.com/sagernet/sing/common"
	"github.com/swipt-automation/SwiptermKit/internal/netstack"

	"golang.org/x/sys/unix"
)

type Network struct {
	stack *netstack.Stack
}

type NetworkStatusHandler interface {
	StatusChanged()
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

func (n *Network) SetStatusHandler(handler NetworkStatusHandler) {
	go func() {
		for {
			select {
			case <-n.stack.Done():
				return
			case <-n.stack.MirrorChanged():
				handler.StatusChanged()
			}
		}
	}()
}

func (n *Network) SetForwarding(udp bool, port uint16, enabled bool) {
	n.stack.SetForwarding(udp, port, enabled)
}

func (n *Network) Status() []NetworkPort {
	return common.Map(n.stack.MirrorStatus(), func(port netstack.MirrorStatus) NetworkPort {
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

func (n *Network) Close() error {
	return n.stack.Close()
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
