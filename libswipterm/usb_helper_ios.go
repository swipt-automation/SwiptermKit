package libswipterm

import (
	"context"
	"encoding/json"
	"log"
	"net"
	"os"
	"os/signal"
	"syscall"

	usbip "github.com/sagernet/sing-usbip"
	E "github.com/sagernet/sing/common/exceptions"
	F "github.com/sagernet/sing/common/format"
	"github.com/sagernet/sing/common/logger"
)

type usbHelper struct {
	service *usbip.ServerService
	tcp     *usbip.ServerListener
}

type usbHelperRequest struct {
	ID      uint64            `json:"id"`
	Method  string            `json:"method"`
	Enabled bool              `json:"enabled"`
	Port    uint16            `json:"port"`
	Devices []usbip.DeviceKey `json:"devices"`
}

type usbHelperReply struct {
	ID    uint64 `json:"id"`
	Error string `json:"error,omitempty"`
}

func RunUSBHelper(listenerFD int32, commandFD int32) error {
	listenerFile := os.NewFile(uintptr(listenerFD), "usbip-listener")
	defer listenerFile.Close()
	commandFile := os.NewFile(uintptr(commandFD), "command")
	commandConn, err := net.FileConn(commandFile)
	_ = commandFile.Close()
	if err != nil {
		return E.Cause(err, "inherit command connection")
	}
	defer commandConn.Close()

	service, err := usbip.NewServerService(context.Background(), usbip.ServerOptions{
		Logger:     usbHelperLogger{logger.NOP()},
		AllDevices: true,
		Listen: func(context.Context) (net.Listener, error) {
			return net.FileListener(listenerFile)
		},
	})
	if err != nil {
		return err
	}
	err = service.Start()
	if err != nil {
		return err
	}

	ctx, stop := signal.NotifyContext(context.Background(), syscall.SIGINT, syscall.SIGTERM, syscall.SIGHUP)
	defer stop()
	stopClose := context.AfterFunc(ctx, func() { _ = commandConn.Close() })
	defer stopClose()

	helper := usbHelper{service: service}
	err = helper.serveCommands(commandConn)
	if E.IsClosedOrCanceled(err) {
		err = nil
	}
	return E.Errors(err, service.Close())
}

func (h *usbHelper) serveCommands(conn net.Conn) error {
	decoder := json.NewDecoder(conn)
	encoder := json.NewEncoder(conn)
	for {
		var request usbHelperRequest
		err := decoder.Decode(&request)
		if err != nil {
			return err
		}
		reply := usbHelperReply{ID: request.ID}
		switch request.Method {
		case "set_tcp_export":
			err = h.setTCPExport(request)
		default:
			err = E.New("unknown method: ", request.Method)
		}
		if err != nil {
			reply.Error = err.Error()
		}
		err = encoder.Encode(reply)
		if err != nil {
			return err
		}
	}
}

func (h *usbHelper) setTCPExport(request usbHelperRequest) error {
	if !request.Enabled {
		if h.tcp == nil {
			return nil
		}
		err := h.tcp.Close()
		h.tcp = nil
		return err
	}
	if request.Port == 0 {
		return E.New("invalid port: ", request.Port)
	}
	selected := make(map[usbip.DeviceKey]struct{}, len(request.Devices))
	for _, device := range request.Devices {
		selected[device] = struct{}{}
	}
	allowed := func(device usbip.DeviceKey) bool {
		if device.Serial != "" {
			device.BusID = ""
		}
		_, ok := selected[device]
		return ok
	}
	if h.tcp != nil && h.tcp.Addr().(*net.TCPAddr).Port == int(request.Port) {
		h.tcp.SetDeviceFilter(allowed)
		return nil
	}
	listener, err := net.ListenTCP("tcp", &net.TCPAddr{Port: int(request.Port)})
	if err != nil {
		return err
	}
	tcp, err := h.service.AddFilteredListener(listener, allowed)
	if err != nil {
		return err
	}
	if h.tcp != nil {
		_ = h.tcp.Close()
	}
	h.tcp = tcp
	return nil
}

type usbHelperLogger struct {
	logger.ContextLogger
}

func (usbHelperLogger) Info(args ...any) {
	log.Print("INFO ", F.ToString(args...))
}

func (usbHelperLogger) Warn(args ...any) {
	log.Print("WARN ", F.ToString(args...))
}

func (usbHelperLogger) Error(args ...any) {
	log.Print("ERROR ", F.ToString(args...))
}
