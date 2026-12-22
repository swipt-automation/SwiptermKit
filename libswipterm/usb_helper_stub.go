//go:build !ios

package libswipterm

import "os"

func RunUSBHelper(listenerFD int32, commandFD int32) error {
	return os.ErrInvalid
}
