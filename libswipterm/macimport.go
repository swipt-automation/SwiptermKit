package libswipterm

import (
	"context"
	"errors"

	"github.com/swipt-automation/SwiptermKit/internal/macimport"
)

type MacCertificateRequest struct {
	Host                      string
	Port                      uint16
	Username                  string
	Password                  string
	TeamIdentifier            string
	PreferredSHA1Fingerprints []string
}

type MacCertificateFailure struct {
	Message              string
	AuthenticationFailed bool
	CertificateNotFound  bool
	KeychainLocked       bool
	LocalNetworkDenied   bool
}

type MacCertificateImport struct {
	PKCS12   []byte
	Password string
	Failure  *MacCertificateFailure
}

func FetchMacCertificate(ctx context.Context, request MacCertificateRequest) (*MacCertificateImport, error) {
	result, err := macimport.Fetch(ctx, macimport.Request{
		Host:                      request.Host,
		Port:                      request.Port,
		Username:                  request.Username,
		Password:                  request.Password,
		TeamIdentifier:            request.TeamIdentifier,
		PreferredSHA1Fingerprints: request.PreferredSHA1Fingerprints,
	})
	if err != nil {
		if ctx.Err() != nil {
			return nil, ctx.Err()
		}
		if failure, ok := errors.AsType[*macimport.Failure](err); ok {
			return &MacCertificateImport{
				Failure: &MacCertificateFailure{
					Message:              failure.Message,
					AuthenticationFailed: failure.AuthenticationFailed,
					CertificateNotFound:  failure.CertificateNotFound,
					KeychainLocked:       failure.KeychainLocked,
					LocalNetworkDenied:   failure.LocalNetworkDenied,
				},
			}, nil
		}
		return nil, err
	}
	return &MacCertificateImport{
		PKCS12:   result.PKCS12,
		Password: result.Password,
	}, nil
}
