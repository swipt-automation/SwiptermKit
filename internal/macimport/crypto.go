package macimport

import (
	"crypto/cipher"
	"crypto/des"
	"crypto/hmac"
	"crypto/rsa"
	"crypto/sha1"
	"crypto/x509"
	"slices"

	E "github.com/sagernet/sing/common/exceptions"

	"golang.org/x/crypto/pbkdf2"
)

const (
	blobMagic            = uint32(0xfade0711)
	dbBlobFixedLength    = 92
	keyBlobFixedLength   = 136
	keychainPBKDF2Rounds = 1000
	tripleDESKeyLength   = 24
	tripleDESBlockSize   = 8
	keychainSaltLength   = 20
)

var magicCMSIV = [tripleDESBlockSize]byte{0x4a, 0xdd, 0xa2, 0x2c, 0x79, 0xe8, 0x21, 0x05}

type databaseBlob struct {
	version         uint32
	startCryptoBlob uint32
	totalLength     uint32
	raw             []byte
	salt            [keychainSaltLength]byte
	iv              [tripleDESBlockSize]byte
	blobSignature   [20]byte
	cryptoBlob      []byte
}

type databaseKeys struct {
	encryptionKey [tripleDESKeyLength]byte
	signingKey    [20]byte
	privateACL    []byte
}

type keyBlob struct {
	version    uint32
	iv         [tripleDESBlockSize]byte
	publicACL  []byte
	cryptoBlob []byte
}

func parseDatabaseBlob(data []byte) (*databaseBlob, error) {
	if len(data) < dbBlobFixedLength {
		return nil, E.New("keychain database blob is truncated")
	}
	if readBigEndianUint32(data, 0) != blobMagic {
		return nil, E.New("invalid keychain database blob magic")
	}
	startCryptoBlob := readBigEndianUint32(data, 8)
	totalLength := readBigEndianUint32(data, 12)
	if startCryptoBlob < dbBlobFixedLength || totalLength < startCryptoBlob || int(totalLength) > len(data) {
		return nil, E.New("invalid keychain database blob offsets")
	}
	blob := &databaseBlob{
		version:         readBigEndianUint32(data, 4),
		startCryptoBlob: startCryptoBlob,
		totalLength:     totalLength,
		raw:             data[:totalLength],
		cryptoBlob:      data[startCryptoBlob:totalLength],
	}
	copy(blob.salt[:], data[44:64])
	copy(blob.iv[:], data[64:72])
	copy(blob.blobSignature[:], data[72:92])
	return blob, nil
}

func (b *databaseBlob) unlockWithPassphrase(passphrase []byte) (*databaseKeys, error) {
	masterKey := pbkdf2.Key(passphrase, b.salt[:], keychainPBKDF2Rounds, tripleDESKeyLength, sha1.New)
	plaintext, err := decryptTripleDES(masterKey, b.iv[:], b.cryptoBlob)
	if err != nil {
		return nil, err
	}
	if len(plaintext) < tripleDESKeyLength+20 {
		return nil, E.New("keychain database keys are truncated")
	}
	keys := &databaseKeys{privateACL: plaintext[tripleDESKeyLength+20:]}
	copy(keys.encryptionKey[:], plaintext[:tripleDESKeyLength])
	copy(keys.signingKey[:], plaintext[tripleDESKeyLength:tripleDESKeyLength+20])
	if b.version != 0x00000100 {
		signature := hmac.New(sha1.New, keys.signingKey[:])
		signature.Write(b.raw[:72])
		signature.Write(b.raw[dbBlobFixedLength:])
		if !hmac.Equal(signature.Sum(nil), b.blobSignature[:]) {
			return nil, E.New("keychain database signature mismatch")
		}
	}
	return keys, nil
}

func parseKeyBlob(data []byte) (*keyBlob, error) {
	if len(data) < keyBlobFixedLength {
		return nil, E.New("key blob is truncated")
	}
	if readBigEndianUint32(data, 0) != blobMagic {
		return nil, E.New("invalid key blob magic")
	}
	startCryptoBlob := readBigEndianUint32(data, 8)
	totalLength := readBigEndianUint32(data, 12)
	if startCryptoBlob < keyBlobFixedLength || totalLength < startCryptoBlob || int(totalLength) > len(data) {
		return nil, E.New("invalid key blob offsets")
	}
	blob := &keyBlob{
		version:    readBigEndianUint32(data, 4),
		publicACL:  data[keyBlobFixedLength:startCryptoBlob],
		cryptoBlob: data[startCryptoBlob:totalLength],
	}
	copy(blob.iv[:], data[16:24])
	return blob, nil
}

func (b *keyBlob) unwrap(encryptionKey []byte) ([]byte, error) {
	outer, err := decryptTripleDES(encryptionKey, magicCMSIV[:], b.cryptoBlob)
	if err != nil {
		return nil, err
	}
	slices.Reverse(outer)
	if len(outer) < tripleDESBlockSize+tripleDESBlockSize {
		return nil, E.New("wrapped key is truncated")
	}
	iv := outer[:tripleDESBlockSize]
	innerCiphertext := outer[tripleDESBlockSize:]
	inner, err := decryptTripleDES(encryptionKey, iv, innerCiphertext)
	if err != nil {
		return nil, err
	}
	if len(inner) < 4 {
		return nil, E.New("unwrapped key is truncated")
	}
	descriptiveLength := readBigEndianUint32(inner, 0)
	if int(descriptiveLength) > len(inner)-4 {
		return nil, E.New("unwrapped key has invalid descriptive data length")
	}
	return inner[4+descriptiveLength:], nil
}

func decryptTripleDES(key []byte, iv []byte, ciphertext []byte) ([]byte, error) {
	if len(key) != tripleDESKeyLength || len(iv) != tripleDESBlockSize {
		return nil, E.New("invalid triple DES key or IV")
	}
	if len(ciphertext) == 0 || len(ciphertext)%tripleDESBlockSize != 0 {
		return nil, E.New("invalid triple DES ciphertext length")
	}
	block, err := des.NewTripleDESCipher(key)
	if err != nil {
		return nil, err
	}
	plaintext := make([]byte, len(ciphertext))
	cipher.NewCBCDecrypter(block, iv).CryptBlocks(plaintext, ciphertext)
	padding := int(plaintext[len(plaintext)-1])
	if padding == 0 || padding > tripleDESBlockSize || padding > len(plaintext) {
		return nil, E.New("invalid padding")
	}
	for _, value := range plaintext[len(plaintext)-padding:] {
		if int(value) != padding {
			return nil, E.New("invalid padding")
		}
	}
	return plaintext[:len(plaintext)-padding], nil
}

func encryptTripleDES(key []byte, iv []byte, plaintext []byte) ([]byte, error) {
	if len(key) != tripleDESKeyLength || len(iv) != tripleDESBlockSize {
		return nil, E.New("invalid triple DES key or IV")
	}
	block, err := des.NewTripleDESCipher(key)
	if err != nil {
		return nil, err
	}
	padding := tripleDESBlockSize - len(plaintext)%tripleDESBlockSize
	padded := make([]byte, len(plaintext)+padding)
	copy(padded, plaintext)
	for index := len(plaintext); index < len(padded); index++ {
		padded[index] = byte(padding)
	}
	ciphertext := make([]byte, len(padded))
	cipher.NewCBCEncrypter(block, iv).CryptBlocks(ciphertext, padded)
	return ciphertext, nil
}

func parseRSAPrivateKey(data []byte) (*rsa.PrivateKey, error) {
	if key, err := x509.ParsePKCS8PrivateKey(data); err == nil {
		if rsaKey, ok := key.(*rsa.PrivateKey); ok {
			return rsaKey, nil
		}
		return nil, E.New("private key is not RSA")
	}
	if key, err := x509.ParsePKCS1PrivateKey(data); err == nil {
		return key, nil
	}
	return nil, E.New("unsupported private key encoding")
}

func rsaPublicKeysEqual(first *rsa.PublicKey, second *rsa.PublicKey) bool {
	return first.E == second.E && first.N.Cmp(second.N) == 0
}

func readBigEndianUint32(data []byte, offset int) uint32 {
	return uint32(data[offset])<<24 | uint32(data[offset+1])<<16 | uint32(data[offset+2])<<8 | uint32(data[offset+3])
}
