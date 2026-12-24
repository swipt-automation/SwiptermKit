package macimport

import (
	"crypto/sha1"
	"crypto/x509"
	"encoding/asn1"
	"encoding/hex"
	"slices"
	"strings"
	"time"
	"unicode"

	E "github.com/sagernet/sing/common/exceptions"
)

type loadedKeychain struct {
	path         string
	database     *keychainDatabase
	certificates []certificateCandidate
	privateKeys  map[string][]privateKeyRecord
}

type certificateCandidate struct {
	keychain      *loadedKeychain
	certificate   *x509.Certificate
	der           []byte
	fingerprint   string
	publicKeyHash []byte
}

type privateKeyRecord struct {
	record *keychainRecord
	label  []byte
}

func loadKeychain(filePath string, database *keychainDatabase) *loadedKeychain {
	keychain := &loadedKeychain{
		path:        filePath,
		database:    database,
		privateKeys: make(map[string][]privateKeyRecord),
	}
	for _, recordType := range []uint32{recordTypeX509Certificate, recordTypeCertificate} {
		table := database.table(recordType)
		if table == nil {
			continue
		}
		for index := range table.records {
			record := &table.records[index]
			if len(record.keyData) == 0 {
				continue
			}
			certificate, err := x509.ParseCertificate(record.keyData)
			if err != nil {
				continue
			}
			publicKeyHash, err := certificatePublicKeyHash(certificate)
			if err != nil {
				continue
			}
			digest := sha1.Sum(record.keyData)
			keychain.certificates = append(keychain.certificates, certificateCandidate{
				keychain:      keychain,
				certificate:   certificate,
				der:           record.keyData,
				fingerprint:   strings.ToUpper(hex.EncodeToString(digest[:])),
				publicKeyHash: publicKeyHash,
			})
		}
	}
	table := database.table(recordTypePrivateKey)
	if table != nil {
		for index := range table.records {
			record := &table.records[index]
			if keyType, ok := recordAttributeUint32(record, "KeyType"); ok && keyType != 42 {
				continue
			}
			labelValue, ok := record.attribute("Label")
			if !ok || len(labelValue.bytes) != 20 {
				continue
			}
			label := append([]byte(nil), labelValue.bytes...)
			labelKey := strings.ToUpper(hex.EncodeToString(label))
			keychain.privateKeys[labelKey] = append(keychain.privateKeys[labelKey], privateKeyRecord{
				record: record,
				label:  label,
			})
		}
	}
	return keychain
}

func certificatePublicKeyHash(certificate *x509.Certificate) ([]byte, error) {
	var outer asn1.RawValue
	if rest, err := asn1.Unmarshal(certificate.RawSubjectPublicKeyInfo, &outer); err != nil || len(rest) != 0 || outer.Tag != asn1.TagSequence {
		return nil, E.New("invalid certificate public key info")
	}
	content := outer.Bytes
	var algorithm asn1.RawValue
	rest, err := asn1.Unmarshal(content, &algorithm)
	if err != nil || len(rest) == 0 {
		return nil, E.New("invalid certificate public key algorithm")
	}
	var subjectPublicKey asn1.RawValue
	rest, err = asn1.Unmarshal(rest, &subjectPublicKey)
	if err != nil || len(rest) != 0 || subjectPublicKey.Tag != asn1.TagBitString || len(subjectPublicKey.Bytes) == 0 {
		return nil, E.New("invalid certificate public key")
	}
	digest := sha1.Sum(subjectPublicKey.Bytes[1:])
	return digest[:], nil
}

func normalizeFingerprint(value string) string {
	var builder strings.Builder
	for _, character := range value {
		switch {
		case character >= '0' && character <= '9':
			builder.WriteRune(character)
		case character >= 'a' && character <= 'f':
			builder.WriteRune(character - 'a' + 'A')
		case character >= 'A' && character <= 'F':
			builder.WriteRune(character)
		case character == ':' || unicode.IsSpace(character):
			continue
		default:
			return ""
		}
	}
	if builder.Len() != 40 {
		return ""
	}
	return builder.String()
}

func selectCertificateFingerprint(
	candidates []certificateCandidate,
	validIdentities map[string]struct{},
	teamIdentifier string,
	preferredFingerprints []string,
	now time.Time,
) (string, error) {
	var valid []certificateCandidate
	for _, candidate := range candidates {
		if _, ok := validIdentities[candidate.fingerprint]; !ok {
			continue
		}
		if !now.Before(candidate.certificate.NotAfter) || now.Before(candidate.certificate.NotBefore) {
			continue
		}
		valid = append(valid, candidate)
	}
	if len(preferredFingerprints) > 0 {
		firstFingerprint := normalizeFingerprint(preferredFingerprints[0])
		if firstFingerprint != "" {
			for _, candidate := range valid {
				if candidate.fingerprint == firstFingerprint {
					return firstFingerprint, nil
				}
			}
		}
		restFingerprints := make(map[string]struct{})
		for _, value := range preferredFingerprints[1:] {
			if fingerprint := normalizeFingerprint(value); fingerprint != "" {
				restFingerprints[fingerprint] = struct{}{}
			}
		}
		if len(restFingerprints) > 0 {
			bestIndex := -1
			for index := range valid {
				candidate := &valid[index]
				if _, ok := restFingerprints[candidate.fingerprint]; !ok {
					continue
				}
				if bestIndex < 0 || candidate.certificate.NotAfter.After(valid[bestIndex].certificate.NotAfter) {
					bestIndex = index
				}
			}
			if bestIndex >= 0 {
				return valid[bestIndex].fingerprint, nil
			}
		}
		return "", &Failure{Message: "no matching certificate fingerprint was found", CertificateNotFound: true}
	}
	teamIdentifier = strings.TrimSpace(teamIdentifier)
	if teamIdentifier == "" {
		return "", &Failure{Message: "no team identifier was provided", CertificateNotFound: true}
	}
	bestIndex := -1
	for index := range valid {
		candidate := &valid[index]
		if !certificateMatchesTeam(candidate.certificate, teamIdentifier) {
			continue
		}
		if bestIndex < 0 || candidate.certificate.NotAfter.After(valid[bestIndex].certificate.NotAfter) {
			bestIndex = index
		}
	}
	if bestIndex < 0 {
		return "", &Failure{Message: "no matching developer certificate was found", CertificateNotFound: true}
	}
	return valid[bestIndex].fingerprint, nil
}

func certificateMatchesTeam(certificate *x509.Certificate, teamIdentifier string) bool {
	if !slices.Contains(certificate.Subject.OrganizationalUnit, teamIdentifier) {
		return false
	}
	commonName := certificate.Subject.CommonName
	return strings.HasPrefix(commonName, "Apple Development:") || strings.HasPrefix(commonName, "iPhone Developer:")
}
