package macimport

type Failure struct {
	Message              string
	AuthenticationFailed bool
	CertificateNotFound  bool
	KeychainLocked       bool
	LocalNetworkDenied   bool
}

func (f *Failure) Error() string {
	return f.Message
}
