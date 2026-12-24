package macimport

import (
	"bytes"
	"crypto/hmac"
	"crypto/rand"
	"crypto/rsa"
	"crypto/sha1"
	"crypto/x509"
	"encoding/asn1"
	"encoding/base64"
	"encoding/hex"
	"math/big"
	"strings"
	"unicode/utf16"

	E "github.com/sagernet/sing/common/exceptions"

	"golang.org/x/crypto/pkcs12"
)

var (
	oidDataContentType                = asn1.ObjectIdentifier{1, 2, 840, 113549, 1, 7, 1}
	oidEncryptedDataContentType       = asn1.ObjectIdentifier{1, 2, 840, 113549, 1, 7, 6}
	oidPBEWithSHA1And3KeyTripleDESCBC = asn1.ObjectIdentifier{1, 2, 840, 113549, 1, 12, 1, 3}
	oidPBEWithSHA1And40BitRC2CBC      = asn1.ObjectIdentifier{1, 2, 840, 113549, 1, 12, 1, 6}
	oidPkcs8ShroudedKeyBag            = asn1.ObjectIdentifier{1, 2, 840, 113549, 1, 12, 10, 1, 2}
	oidCertBag                        = asn1.ObjectIdentifier{1, 2, 840, 113549, 1, 12, 10, 1, 3}
	oidX509Certificate                = asn1.ObjectIdentifier{1, 2, 840, 113549, 1, 9, 22, 1}
	oidFriendlyName                   = asn1.ObjectIdentifier{1, 2, 840, 113549, 1, 9, 20}
	oidLocalKeyID                     = asn1.ObjectIdentifier{1, 2, 840, 113549, 1, 9, 21}
	oidSHA1                           = asn1.ObjectIdentifier{1, 3, 14, 3, 2, 26}
)

const pkcs12PBEIterations = 2048

func encodePKCS12(certificateDER []byte, privateKey *rsa.PrivateKey, friendlyName string, password string) ([]byte, error) {
	certificate, err := x509.ParseCertificate(certificateDER)
	if err != nil {
		return nil, E.Cause(err, "parse certificate")
	}
	publicKeyHash, err := certificatePublicKeyHash(certificate)
	if err != nil {
		return nil, err
	}
	pkcs8, err := x509.MarshalPKCS8PrivateKey(privateKey)
	if err != nil {
		return nil, E.Cause(err, "marshal private key")
	}
	friendlyNameAttribute := derSequence(derOID(oidFriendlyName), derSet(derBMPString(friendlyName)))
	localKeyIDAttribute := derSequence(derOID(oidLocalKeyID), derSet(derOctetString(publicKeyHash)))
	bagAttributes := derSet(friendlyNameAttribute, localKeyIDAttribute)
	certBag := derSequence(
		derOID(oidX509Certificate),
		derContextExplicit(0, derOctetString(certificateDER)),
	)
	certSafeBag := derSequence(
		derOID(oidCertBag),
		derContextExplicit(0, certBag),
		bagAttributes,
	)
	certSafeContents := derSequence(certSafeBag)
	certAlgorithm, certCiphertext, err := encryptPKCS12PBE(oidPBEWithSHA1And40BitRC2CBC, password, certSafeContents)
	if err != nil {
		return nil, err
	}
	certEncryptedContentInfo := derSequence(
		derOID(oidDataContentType),
		certAlgorithm,
		derElement(0x80, certCiphertext),
	)
	certEncryptedData := derSequence(derInteger(0), certEncryptedContentInfo)
	certContentInfo := derSequence(derOID(oidEncryptedDataContentType), derContextExplicit(0, certEncryptedData))

	keyAlgorithm, keyCiphertext, err := encryptPKCS12PBE(oidPBEWithSHA1And3KeyTripleDESCBC, password, pkcs8)
	if err != nil {
		return nil, err
	}
	encryptedPrivateKeyInfo := derSequence(keyAlgorithm, derOctetString(keyCiphertext))
	keySafeBag := derSequence(
		derOID(oidPkcs8ShroudedKeyBag),
		derContextExplicit(0, encryptedPrivateKeyInfo),
		bagAttributes,
	)
	keySafeContents := derSequence(keySafeBag)
	keyContentInfo := derSequence(
		derOID(oidDataContentType),
		derContextExplicit(0, derOctetString(keySafeContents)),
	)

	authenticatedSafe := derSequence(certContentInfo, keyContentInfo)
	authSafe := derSequence(
		derOID(oidDataContentType),
		derContextExplicit(0, derOctetString(authenticatedSafe)),
	)

	macSalt := make([]byte, 8)
	if _, err = rand.Read(macSalt); err != nil {
		return nil, err
	}
	macPassword := bmpPassword(password)
	macKey := pkcs12KDF(macPassword, macSalt, 3, 1, 20)
	hmacHash := hmac.New(sha1.New, macKey)
	hmacHash.Write(authenticatedSafe)
	digestInfo := derSequence(
		derSequence(derOID(oidSHA1), derNull()),
		derOctetString(hmacHash.Sum(nil)),
	)
	macData := derSequence(digestInfo, derOctetString(macSalt), derInteger(1))
	return derSequence(derInteger(3), authSafe, macData), nil
}

func extractExportedIdentity(pkcs12Data []byte, password string, targetFingerprint string) ([]byte, *rsa.PrivateKey, string, error) {
	blocks, err := pkcs12.ToPEM(pkcs12Data, password)
	if err != nil {
		return nil, nil, "", err
	}
	var targetDER []byte
	var targetCertificate *x509.Certificate
	var privateKeys []*rsa.PrivateKey
	for _, block := range blocks {
		switch block.Type {
		case "CERTIFICATE":
			certificate, err := x509.ParseCertificate(block.Bytes)
			if err != nil {
				continue
			}
			digest := sha1.Sum(block.Bytes)
			if strings.EqualFold(hex.EncodeToString(digest[:]), targetFingerprint) {
				targetDER = block.Bytes
				targetCertificate = certificate
			}
		case "PRIVATE KEY":
			if key, err := x509.ParsePKCS8PrivateKey(block.Bytes); err == nil {
				if rsaKey, ok := key.(*rsa.PrivateKey); ok {
					privateKeys = append(privateKeys, rsaKey)
				}
				continue
			}
			if key, err := x509.ParsePKCS1PrivateKey(block.Bytes); err == nil {
				privateKeys = append(privateKeys, key)
			}
		}
	}
	if targetDER == nil || targetCertificate == nil {
		return nil, nil, "", E.New("exported PKCS#12 does not contain the target certificate")
	}
	certificateKey, ok := targetCertificate.PublicKey.(*rsa.PublicKey)
	if !ok {
		return nil, nil, "", E.New("target certificate does not contain an RSA public key")
	}
	for _, privateKey := range privateKeys {
		if rsaPublicKeysEqual(certificateKey, &privateKey.PublicKey) {
			return targetDER, privateKey, targetCertificate.Subject.CommonName, nil
		}
	}
	return nil, nil, "", E.New("exported PKCS#12 does not contain the private key for the target certificate")
}

func encryptPKCS12PBE(oid asn1.ObjectIdentifier, password string, plaintext []byte) ([]byte, []byte, error) {
	salt := make([]byte, 8)
	if _, err := rand.Read(salt); err != nil {
		return nil, nil, err
	}
	bmp := bmpPassword(password)
	var keyLength int
	if oid.Equal(oidPBEWithSHA1And40BitRC2CBC) {
		keyLength = 5
	} else {
		keyLength = tripleDESKeyLength
	}
	key := pkcs12KDF(bmp, salt, 1, pkcs12PBEIterations, keyLength)
	iv := pkcs12KDF(bmp, salt, 2, pkcs12PBEIterations, tripleDESBlockSize)
	var ciphertext []byte
	var err error
	if oid.Equal(oidPBEWithSHA1And40BitRC2CBC) {
		ciphertext, err = encryptRC2CBC(key, iv, plaintext, 40)
	} else {
		ciphertext, err = encryptTripleDES(key, iv, plaintext)
	}
	if err != nil {
		return nil, nil, err
	}
	parameters := derSequence(derOctetString(salt), derInteger(pkcs12PBEIterations))
	return derSequence(derOID(oid), parameters), ciphertext, nil
}

func randomPassword() (string, error) {
	raw := make([]byte, 24)
	if _, err := rand.Read(raw); err != nil {
		return "", err
	}
	return base64.RawURLEncoding.EncodeToString(raw), nil
}

func bmpPassword(password string) []byte {
	encoded := utf16.Encode([]rune(password))
	result := make([]byte, 0, len(encoded)*2+2)
	for _, value := range encoded {
		result = append(result, byte(value>>8), byte(value))
	}
	return append(result, 0, 0)
}

func pkcs12KDF(password []byte, salt []byte, id byte, iterations int, keyLength int) []byte {
	const (
		hashOutput = 20
		blockSize  = 64
	)
	diversifier := bytes.Repeat([]byte{id}, blockSize)
	saltBlock := fillWithRepeats(salt, blockSize)
	passwordBlock := fillWithRepeats(password, blockSize)
	input := append(saltBlock, passwordBlock...)
	hashCount := (keyLength + hashOutput - 1) / hashOutput
	result := make([]byte, 0, hashCount*hashOutput)
	for index := range hashCount {
		hashInput := make([]byte, 0, len(diversifier)+len(input))
		hashInput = append(hashInput, diversifier...)
		hashInput = append(hashInput, input...)
		digest := sha1.Sum(hashInput)
		for range iterations - 1 {
			digest = sha1.Sum(digest[:])
		}
		result = append(result, digest[:]...)
		if index == hashCount-1 {
			break
		}
		expanded := fillWithRepeats(digest[:], blockSize)
		base := new(big.Int).SetBytes(expanded)
		for offset := 0; offset < len(input); offset += blockSize {
			block := new(big.Int).SetBytes(input[offset : offset+blockSize])
			block.Add(block, base)
			block.Add(block, big.NewInt(1))
			encoded := block.Bytes()
			start := offset + blockSize - len(encoded)
			if len(encoded) > blockSize {
				start = offset
				encoded = encoded[len(encoded)-blockSize:]
			}
			clear(input[offset:start])
			copy(input[start:offset+blockSize], encoded)
		}
	}
	return result[:keyLength]
}

func fillWithRepeats(pattern []byte, blockSize int) []byte {
	if len(pattern) == 0 {
		return nil
	}
	length := blockSize * ((len(pattern) + blockSize - 1) / blockSize)
	result := make([]byte, 0, length)
	for len(result) < length {
		result = append(result, pattern...)
	}
	return result[:length]
}

func derElement(tag byte, content []byte) []byte {
	length := len(content)
	var result []byte
	result = append(result, tag)
	if length < 0x80 {
		result = append(result, byte(length))
	} else {
		var lengthBytes [8]byte
		count := 0
		for value := length; value > 0; value >>= 8 {
			lengthBytes[len(lengthBytes)-1-count] = byte(value)
			count++
		}
		result = append(result, byte(0x80|count))
		result = append(result, lengthBytes[len(lengthBytes)-count:]...)
	}
	return append(result, content...)
}

func derSequence(elements ...[]byte) []byte {
	return derElement(0x30, bytes.Join(elements, nil))
}

func derSet(elements ...[]byte) []byte {
	return derElement(0x31, bytes.Join(elements, nil))
}

func derOID(oid asn1.ObjectIdentifier) []byte {
	encoded, err := asn1.Marshal(oid)
	if err != nil {
		panic(err)
	}
	return encoded
}

func derInteger(value int) []byte {
	encoded, err := asn1.Marshal(value)
	if err != nil {
		panic(err)
	}
	return encoded
}

func derOctetString(value []byte) []byte {
	return derElement(0x04, value)
}

func derNull() []byte {
	return []byte{0x05, 0x00}
}

func derContextExplicit(tag int, content []byte) []byte {
	return derElement(byte(0xa0|tag), content)
}

func derBMPString(value string) []byte {
	encoded := utf16.Encode([]rune(value))
	content := make([]byte, 0, len(encoded)*2)
	for _, codeUnit := range encoded {
		content = append(content, byte(codeUnit>>8), byte(codeUnit))
	}
	return derElement(0x1e, content)
}

type rc2Cipher struct {
	k [64]uint16
}

var rc2PiTable = [256]byte{
	0xd9, 0x78, 0xf9, 0xc4, 0x19, 0xdd, 0xb5, 0xed, 0x28, 0xe9, 0xfd, 0x79, 0x4a, 0xa0, 0xd8, 0x9d,
	0xc6, 0x7e, 0x37, 0x83, 0x2b, 0x76, 0x53, 0x8e, 0x62, 0x4c, 0x64, 0x88, 0x44, 0x8b, 0xfb, 0xa2,
	0x17, 0x9a, 0x59, 0xf5, 0x87, 0xb3, 0x4f, 0x13, 0x61, 0x45, 0x6d, 0x8d, 0x09, 0x81, 0x7d, 0x32,
	0xbd, 0x8f, 0x40, 0xeb, 0x86, 0xb7, 0x7b, 0x0b, 0xf0, 0x95, 0x21, 0x22, 0x5c, 0x6b, 0x4e, 0x82,
	0x54, 0xd6, 0x65, 0x93, 0xce, 0x60, 0xb2, 0x1c, 0x73, 0x56, 0xc0, 0x14, 0xa7, 0x8c, 0xf1, 0xdc,
	0x12, 0x75, 0xca, 0x1f, 0x3b, 0xbe, 0xe4, 0xd1, 0x42, 0x3d, 0xd4, 0x30, 0xa3, 0x3c, 0xb6, 0x26,
	0x6f, 0xbf, 0x0e, 0xda, 0x46, 0x69, 0x07, 0x57, 0x27, 0xf2, 0x1d, 0x9b, 0xbc, 0x94, 0x43, 0x03,
	0xf8, 0x11, 0xc7, 0xf6, 0x90, 0xef, 0x3e, 0xe7, 0x06, 0xc3, 0xd5, 0x2f, 0xc8, 0x66, 0x1e, 0xd7,
	0x08, 0xe8, 0xea, 0xde, 0x80, 0x52, 0xee, 0xf7, 0x84, 0xaa, 0x72, 0xac, 0x35, 0x4d, 0x6a, 0x2a,
	0x96, 0x1a, 0xd2, 0x71, 0x5a, 0x15, 0x49, 0x74, 0x4b, 0x9f, 0xd0, 0x5e, 0x04, 0x18, 0xa4, 0xec,
	0xc2, 0xe0, 0x41, 0x6e, 0x0f, 0x51, 0xcb, 0xcc, 0x24, 0x91, 0xaf, 0x50, 0xa1, 0xf4, 0x70, 0x39,
	0x99, 0x7c, 0x3a, 0x85, 0x23, 0xb8, 0xb4, 0x7a, 0xfc, 0x02, 0x36, 0x5b, 0x25, 0x55, 0x97, 0x31,
	0x2d, 0x5d, 0xfa, 0x98, 0xe3, 0x8a, 0x92, 0xae, 0x05, 0xdf, 0x29, 0x10, 0x67, 0x6c, 0xba, 0xc9,
	0xd3, 0x00, 0xe6, 0xcf, 0xe1, 0x9e, 0xa8, 0x2c, 0x63, 0x16, 0x01, 0x3f, 0x58, 0xe2, 0x89, 0xa9,
	0x0d, 0x38, 0x34, 0x1b, 0xab, 0x33, 0xff, 0xb0, 0xbb, 0x48, 0x0c, 0x5f, 0xb9, 0xb1, 0xcd, 0x2e,
	0xc5, 0xf3, 0xdb, 0x47, 0xe5, 0xa5, 0x9c, 0x77, 0x0a, 0xa6, 0x20, 0x68, 0xfe, 0x7f, 0xc1, 0xad,
}

func newRC2Cipher(key []byte, effectiveBits int) *rc2Cipher {
	var expanded [128]byte
	copy(expanded[:], key)
	keyLength := len(key)
	t8 := (effectiveBits + 7) / 8
	mask := byte(255 % int(1<<(8+effectiveBits-8*t8)))
	for index := keyLength; index < len(expanded); index++ {
		expanded[index] = rc2PiTable[expanded[index-1]+expanded[index-keyLength]]
	}
	expanded[len(expanded)-t8] = rc2PiTable[expanded[len(expanded)-t8]&mask]
	for index := len(expanded) - 1 - t8; index >= 0; index-- {
		expanded[index] = rc2PiTable[expanded[index+1]^expanded[index+t8]]
	}
	cipher := &rc2Cipher{}
	for index := range cipher.k {
		cipher.k[index] = uint16(expanded[2*index]) + uint16(expanded[2*index+1])*256
	}
	return cipher
}

func rotateLeft16(value uint16, shift int) uint16 {
	return value<<shift | value>>(16-shift)
}

func (c *rc2Cipher) encryptBlock(dst []byte, src []byte) {
	r0 := uint16(src[0]) | uint16(src[1])<<8
	r1 := uint16(src[2]) | uint16(src[3])<<8
	r2 := uint16(src[4]) | uint16(src[5])<<8
	r3 := uint16(src[6]) | uint16(src[7])<<8
	j := 0
	for j <= 16 {
		r0 = rotateLeft16(r0+c.k[j]+(r3&r2)+((^r3)&r1), 1)
		j++
		r1 = rotateLeft16(r1+c.k[j]+(r0&r3)+((^r0)&r2), 2)
		j++
		r2 = rotateLeft16(r2+c.k[j]+(r1&r0)+((^r1)&r3), 3)
		j++
		r3 = rotateLeft16(r3+c.k[j]+(r2&r1)+((^r2)&r0), 5)
		j++
	}
	r0 += c.k[r3&63]
	r1 += c.k[r0&63]
	r2 += c.k[r1&63]
	r3 += c.k[r2&63]
	for j <= 40 {
		r0 = rotateLeft16(r0+c.k[j]+(r3&r2)+((^r3)&r1), 1)
		j++
		r1 = rotateLeft16(r1+c.k[j]+(r0&r3)+((^r0)&r2), 2)
		j++
		r2 = rotateLeft16(r2+c.k[j]+(r1&r0)+((^r1)&r3), 3)
		j++
		r3 = rotateLeft16(r3+c.k[j]+(r2&r1)+((^r2)&r0), 5)
		j++
	}
	r0 += c.k[r3&63]
	r1 += c.k[r0&63]
	r2 += c.k[r1&63]
	r3 += c.k[r2&63]
	for j <= 60 {
		r0 = rotateLeft16(r0+c.k[j]+(r3&r2)+((^r3)&r1), 1)
		j++
		r1 = rotateLeft16(r1+c.k[j]+(r0&r3)+((^r0)&r2), 2)
		j++
		r2 = rotateLeft16(r2+c.k[j]+(r1&r0)+((^r1)&r3), 3)
		j++
		r3 = rotateLeft16(r3+c.k[j]+(r2&r1)+((^r2)&r0), 5)
		j++
	}
	dst[0] = byte(r0)
	dst[1] = byte(r0 >> 8)
	dst[2] = byte(r1)
	dst[3] = byte(r1 >> 8)
	dst[4] = byte(r2)
	dst[5] = byte(r2 >> 8)
	dst[6] = byte(r3)
	dst[7] = byte(r3 >> 8)
}

func encryptRC2CBC(key []byte, iv []byte, plaintext []byte, effectiveBits int) ([]byte, error) {
	if len(iv) != 8 {
		return nil, E.New("invalid RC2 IV length")
	}
	cipher := newRC2Cipher(key, effectiveBits)
	padding := 8 - len(plaintext)%8
	padded := make([]byte, len(plaintext)+padding)
	copy(padded, plaintext)
	for index := len(plaintext); index < len(padded); index++ {
		padded[index] = byte(padding)
	}
	output := make([]byte, len(padded))
	var previous [8]byte
	copy(previous[:], iv)
	var block [8]byte
	for offset := 0; offset < len(padded); offset += 8 {
		for index := range 8 {
			block[index] = padded[offset+index] ^ previous[index]
		}
		cipher.encryptBlock(output[offset:offset+8], block[:])
		copy(previous[:], output[offset:offset+8])
	}
	return output, nil
}
