package macimport

import (
	"bytes"
	"context"
	"errors"
	"io"
	"net"
	"strconv"
	"strings"
	"time"

	E "github.com/sagernet/sing/common/exceptions"

	"golang.org/x/crypto/ssh"
	"golang.org/x/sys/unix"
)

const (
	sshCommandTimeout = 20 * time.Second
	sshDialTimeout    = 15 * time.Second
)

type sshClient struct {
	client *ssh.Client
}

func dialSSH(ctx context.Context, host string, port uint16, username string, password string) (*sshClient, error) {
	if port == 0 {
		port = 22
	}
	if len(host) > 2 && host[0] == '[' && host[len(host)-1] == ']' {
		host = host[1 : len(host)-1]
	}
	address := net.JoinHostPort(host, strconv.Itoa(int(port)))
	dialCtx, cancel := context.WithTimeout(ctx, sshDialTimeout)
	defer cancel()
	var dialer net.Dialer
	conn, err := dialer.DialContext(dialCtx, "tcp", address)
	if err != nil {
		if ctx.Err() != nil {
			return nil, ctx.Err()
		}
		failure := &Failure{Message: "connect to " + address + ": " + err.Error()}
		failure.LocalNetworkDenied = errors.Is(err, unix.EHOSTUNREACH)
		return nil, failure
	}
	stopClose := context.AfterFunc(ctx, func() {
		_ = conn.Close()
	})
	defer stopClose()
	_ = conn.SetDeadline(time.Now().Add(sshDialTimeout))
	sshConn, channels, requests, err := ssh.NewClientConn(conn, address, &ssh.ClientConfig{
		User: username,
		Auth: []ssh.AuthMethod{
			ssh.Password(password),
			ssh.KeyboardInteractive(func(_ string, _ string, questions []string, _ []bool) ([]string, error) {
				answers := make([]string, len(questions))
				for index := range answers {
					answers[index] = password
				}
				return answers, nil
			}),
		},
		HostKeyCallback: ssh.InsecureIgnoreHostKey(),
	})
	if err != nil {
		_ = conn.Close()
		if ctx.Err() != nil {
			return nil, ctx.Err()
		}
		message := err.Error()
		if strings.Contains(message, "unable to authenticate") || strings.Contains(message, "no supported methods remain") {
			return nil, &Failure{Message: message, AuthenticationFailed: true}
		}
		if dialCtx.Err() != nil {
			return nil, &Failure{Message: "SSH handshake with " + address + " timed out"}
		}
		return nil, &Failure{Message: message}
	}
	_ = conn.SetDeadline(time.Time{})
	return &sshClient{client: ssh.NewClient(sshConn, channels, requests)}, nil
}

func (c *sshClient) close() {
	_ = c.client.Close()
}

func (c *sshClient) run(ctx context.Context, command string, stdin io.Reader, timeout time.Duration) ([]byte, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	commandCtx, cancel := context.WithTimeout(ctx, timeout)
	defer cancel()
	session, err := c.client.NewSession()
	if err != nil {
		if ctx.Err() != nil {
			return nil, ctx.Err()
		}
		return nil, err
	}
	defer session.Close()
	var stdout bytes.Buffer
	var stderr bytes.Buffer
	session.Stdin = stdin
	session.Stdout = &stdout
	session.Stderr = &stderr
	if err = session.Start(command); err != nil {
		if ctx.Err() != nil {
			return nil, ctx.Err()
		}
		return nil, err
	}
	done := make(chan error, 1)
	go func() {
		done <- session.Wait()
	}()
	select {
	case err = <-done:
	case <-commandCtx.Done():
		_ = session.Close()
		<-done
		if ctx.Err() != nil {
			return nil, ctx.Err()
		}
		return nil, context.DeadlineExceeded
	}
	if err != nil {
		if ctx.Err() != nil {
			return nil, ctx.Err()
		}
		if commandCtx.Err() != nil {
			return nil, context.DeadlineExceeded
		}
		message := strings.TrimSpace(stderr.String())
		if message == "" {
			message = err.Error()
		}
		return nil, E.New(message)
	}
	return stdout.Bytes(), nil
}

func shellQuote(value string) string {
	value = strings.ReplaceAll(value, `\`, `\\`)
	value = strings.ReplaceAll(value, `"`, `\"`)
	value = strings.ReplaceAll(value, `$`, `\$`)
	value = strings.ReplaceAll(value, "`", "\\`")
	return `"` + value + `"`
}
