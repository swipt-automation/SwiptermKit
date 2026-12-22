package libswipterm

import (
	"context"
	"crypto/sha256"
	"crypto/sha512"
	"encoding/hex"
	"errors"
	"hash"
	"io"
	"net/http"
	"net/http/httptrace"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"syscall"
	"time"

	E "github.com/sagernet/sing/common/exceptions"
)

const (
	userAgent        = "SwiptermKit/1.0"
	idleTimeout      = 60 * time.Second
	readBufferSize   = 64 << 10
	progressInterval = 100 * time.Millisecond
)

var httpClient = func() *http.Client {
	transport := http.DefaultTransport.(*http.Transport).Clone()
	transport.TLSHandshakeTimeout = 0
	return &http.Client{Transport: transport}
}()

type HTTPRequest struct {
	URL     string
	Method  string
	Headers []HTTPHeader
}

type HTTPHeader struct {
	Name  string
	Value string
}

type HTTPDownloadHandler interface {
	Progress(written int64, total int64)
}

type HTTPResponse struct {
	ctx         context.Context
	cancel      context.CancelCauseFunc
	idle        *time.Timer
	response    *http.Response
	errorNumber int32
}

func ExecuteHTTP(ctx context.Context, request HTTPRequest) (*HTTPResponse, error) {
	r := &HTTPResponse{}
	r.ctx, r.cancel = context.WithCancelCause(context.Background())
	r.idle = time.AfterFunc(idleTimeout, func() {
		r.cancel(context.DeadlineExceeded)
	})
	err := r.run(ctx, func() error {
		return r.execute(request)
	})
	r.idle.Stop()
	if err != nil {
		r.cancel(err)
		return nil, err
	}
	return r, nil
}

func (r *HTTPResponse) execute(request HTTPRequest) error {
	httpRequest, err := http.NewRequestWithContext(httptrace.WithClientTrace(r.ctx, &httptrace.ClientTrace{
		GotConn: func(httptrace.GotConnInfo) {
			r.idle.Reset(idleTimeout)
		},
	}), request.Method, request.URL, nil)
	if err != nil {
		return err
	}
	httpRequest.Header.Set("User-Agent", userAgent)
	for _, header := range request.Headers {
		httpRequest.Header.Set(header.Name, header.Value)
	}
	r.response, err = httpClient.Do(httpRequest)
	return err
}

// run aborts the request when ctx is done before step returns.
func (r *HTTPResponse) run(ctx context.Context, step func() error) error {
	stop := context.AfterFunc(ctx, func() {
		r.cancel(context.Canceled)
	})
	defer stop()
	err := step()
	if err != nil && r.ctx.Err() != nil {
		return context.Cause(r.ctx)
	}
	return err
}

func (r *HTTPResponse) StatusCode() int {
	return r.response.StatusCode
}

func (r *HTTPResponse) URL() string {
	return r.response.Request.URL.String()
}

func (r *HTTPResponse) Headers() []HTTPHeader {
	headers := make([]HTTPHeader, 0, len(r.response.Header))
	for name, values := range r.response.Header {
		headers = append(headers, HTTPHeader{Name: name, Value: strings.Join(values, ", ")})
	}
	return headers
}

// ErrorNumber is the errno of the file operation that failed the download, or zero.
func (r *HTTPResponse) ErrorNumber() int32 {
	return r.errorNumber
}

func (r *HTTPResponse) fileError(err error) error {
	if errno, ok := errors.AsType[syscall.Errno](err); ok {
		r.errorNumber = int32(errno)
	}
	return err
}

func (r *HTTPResponse) ReadAll(ctx context.Context) ([]byte, error) {
	var content []byte
	err := r.run(ctx, func() error {
		var err error
		content, err = io.ReadAll(idleReader{r})
		return err
	})
	return content, err
}

func (r *HTTPResponse) Download(ctx context.Context, destination string, digest string, size int64, handler HTTPDownloadHandler) error {
	return r.run(ctx, func() error {
		return r.download(destination, digest, size, handler)
	})
}

func (r *HTTPResponse) download(destination string, digest string, size int64, handler HTTPDownloadHandler) error {
	var (
		hasher   hash.Hash
		expected []byte
	)
	if digest != "" {
		algorithm, encoded, _ := strings.Cut(digest, ":")
		switch algorithm {
		case "sha256":
			hasher = sha256.New()
		case "sha512":
			hasher = sha512.New()
		default:
			return E.New("unsupported digest algorithm: ", algorithm)
		}
		var err error
		expected, err = hex.DecodeString(encoded)
		if err != nil || len(expected) != hasher.Size() {
			return E.New("invalid digest: ", digest)
		}
	}
	file, err := os.CreateTemp(filepath.Dir(destination), "."+filepath.Base(destination)+".*")
	if err != nil {
		return r.fileError(err)
	}
	err = r.transfer(file, hasher, size, handler)
	if err == nil && size >= 0 {
		var info os.FileInfo
		info, err = file.Stat()
		if err == nil && info.Size() != size {
			err = E.New("downloaded size ", info.Size(), " does not match expected size ", size)
		}
	}
	if err == nil && hasher != nil && !slices.Equal(hasher.Sum(nil), expected) {
		err = E.New("downloaded content does not match digest ", digest)
	}
	err = E.Append(err, file.Close(), func(err error) error {
		return r.fileError(E.Cause(err, "close ", file.Name()))
	})
	if err == nil {
		err = os.Rename(file.Name(), destination)
		if err != nil {
			err = r.fileError(err)
		}
	}
	if err != nil {
		os.Remove(file.Name())
	}
	return err
}

func (r *HTTPResponse) transfer(file *os.File, hasher hash.Hash, size int64, handler HTTPDownloadHandler) error {
	buffer := make([]byte, readBufferSize)
	total := r.response.ContentLength
	if size >= 0 {
		total = size
	}
	var (
		written  int64
		reported time.Time
	)
	for {
		n, err := idleReader{r}.Read(buffer)
		if n > 0 {
			_, writeErr := file.Write(buffer[:n])
			if writeErr != nil {
				return r.fileError(writeErr)
			}
			if hasher != nil {
				hasher.Write(buffer[:n])
			}
			written += int64(n)
			if size >= 0 && written > size {
				return E.New("download exceeds expected size ", size)
			}
			if time.Since(reported) >= progressInterval {
				reported = time.Now()
				handler.Progress(written, total)
			}
		}
		if errors.Is(err, io.EOF) {
			handler.Progress(written, total)
			return nil
		}
		if err != nil {
			return err
		}
	}
}

func (r *HTTPResponse) Close() {
	r.cancel(context.Canceled)
	r.response.Body.Close()
}

type idleReader struct {
	response *HTTPResponse
}

func (r idleReader) Read(buffer []byte) (int, error) {
	r.response.idle.Reset(idleTimeout)
	n, err := r.response.response.Body.Read(buffer)
	r.response.idle.Stop()
	return n, err
}
