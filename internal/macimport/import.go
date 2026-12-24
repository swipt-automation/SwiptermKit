package macimport

import (
	"context"
	"crypto/hmac"
	"crypto/rsa"
	"crypto/sha256"
	"encoding/base64"
	"encoding/hex"
	"encoding/xml"
	"errors"
	"path"
	"strconv"
	"strings"
	"time"

	E "github.com/sagernet/sing/common/exceptions"
)

const exportCommandTimeout = 10 * time.Second

type Request struct {
	Host                      string
	Port                      uint16
	Username                  string
	Password                  string
	TeamIdentifier            string
	PreferredSHA1Fingerprints []string
}

type Result struct {
	PKCS12   []byte
	Password string
}

func Fetch(ctx context.Context, request Request) (*Result, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	if request.Host == "" {
		return nil, &Failure{Message: "missing host"}
	}
	client, err := dialSSH(ctx, request.Host, request.Port, request.Username, request.Password)
	if err != nil {
		return nil, err
	}
	defer client.close()

	homeOutput, err := client.runChecked(ctx, `printf '%s\n' "$HOME"`, "read remote home directory")
	if err != nil {
		return nil, err
	}
	home := strings.TrimSpace(string(homeOutput))
	if !strings.HasPrefix(home, "/") {
		return nil, &Failure{Message: "remote home directory is invalid"}
	}
	loginKeychainPath := path.Join(home, "Library", "Keychains", "login.keychain-db")

	listOutput, err := client.runChecked(ctx, "/usr/bin/security list-keychains -d user", "list keychains")
	if err != nil {
		return nil, err
	}
	keychainPaths := parseKeychainList(listOutput)
	keychainPaths = uniqueKeychainPaths(keychainPaths, loginKeychainPath)

	var loadedKeychains []*loadedKeychain
	for _, keychainPath := range keychainPaths {
		output, err := client.run(ctx, "/bin/cat "+shellQuote(keychainPath), nil, sshCommandTimeout)
		if err != nil {
			if ctx.Err() != nil {
				return nil, ctx.Err()
			}
			if keychainPath == loginKeychainPath {
				return nil, commandError(ctx, err, "read login keychain")
			}
			continue
		}
		database, err := parseKeychain(output)
		if err != nil {
			if keychainPath == loginKeychainPath {
				return nil, &Failure{Message: "cannot parse login keychain: " + err.Error()}
			}
			continue
		}
		loadedKeychains = append(loadedKeychains, loadKeychain(keychainPath, database))
	}
	if len(loadedKeychains) == 0 {
		return nil, &Failure{Message: "no readable keychain was found"}
	}

	identityArgs := []string{"/usr/bin/security", "find-identity", "-v", "-p", "codesigning"}
	for _, keychain := range loadedKeychains {
		identityArgs = append(identityArgs, shellQuote(keychain.path))
	}
	identityOutput, err := client.runChecked(ctx, strings.Join(identityArgs, " "), "list code signing identities")
	if err != nil {
		return nil, err
	}
	validIdentities := parseValidIdentityFingerprints(identityOutput)

	var candidates []certificateCandidate
	for _, keychain := range loadedKeychains {
		candidates = append(candidates, keychain.certificates...)
	}
	fingerprint, err := selectCertificateFingerprint(
		candidates,
		validIdentities,
		request.TeamIdentifier,
		request.PreferredSHA1Fingerprints,
		time.Now(),
	)
	if err != nil {
		return nil, err
	}

	var occurrences []certificateCandidate
	for _, candidate := range candidates {
		if candidate.fingerprint == fingerprint {
			occurrences = append(occurrences, candidate)
		}
	}
	var lastErr error
	for _, candidate := range occurrences {
		result, err := exportCertificate(ctx, client, candidate, request, loginKeychainPath, loadedKeychains)
		if err == nil {
			return result, nil
		}
		if ctx.Err() != nil {
			return nil, ctx.Err()
		}
		lastErr = err
	}
	if lastErr == nil {
		lastErr = &Failure{Message: "matching certificate was not found", CertificateNotFound: true}
	}
	return nil, lastErr
}

func exportCertificate(
	ctx context.Context,
	client *sshClient,
	candidate certificateCandidate,
	request Request,
	loginKeychainPath string,
	loadedKeychains []*loadedKeychain,
) (*Result, error) {
	labelKey := strings.ToUpper(hex.EncodeToString(candidate.publicKeyHash))
	keychains := []*loadedKeychain{candidate.keychain}
	for _, keychain := range loadedKeychains {
		if keychain != candidate.keychain {
			keychains = append(keychains, keychain)
		}
	}
	var lastErr error
	for _, keychain := range keychains {
		for _, keyRecord := range keychain.privateKeys[labelKey] {
			result, err := exportFromKeychain(ctx, client, keychain, keyRecord, candidate, request, loginKeychainPath)
			if err == nil {
				return result, nil
			}
			if ctx.Err() != nil {
				return nil, ctx.Err()
			}
			lastErr = err
		}
	}
	if lastErr != nil {
		return nil, lastErr
	}
	return nil, &Failure{Message: "matching private key was not found", CertificateNotFound: true}
}

func exportFromKeychain(
	ctx context.Context,
	client *sshClient,
	keychain *loadedKeychain,
	keyRecord privateKeyRecord,
	candidate certificateCandidate,
	request Request,
	loginKeychainPath string,
) (*Result, error) {
	metadataRecord, err := keychain.database.metadataRecord()
	if err != nil {
		return nil, &Failure{Message: err.Error()}
	}
	blob, err := parseDatabaseBlob(metadataRecord.keyData)
	if err != nil {
		return nil, &Failure{Message: err.Error()}
	}
	keyBlob, err := parseKeyBlob(keyRecord.record.keyData)
	if err != nil {
		return nil, &Failure{Message: "cannot parse private key record: " + err.Error()}
	}
	isLoginKeychain := path.Clean(keychain.path) == path.Clean(loginKeychainPath)
	customKeychain := !isLoginKeychain
	passwords := []string{request.Password}
	if customKeychain && request.Password != "" {
		passwords = append(passwords, "")
	}
	certificateKey, ok := candidate.certificate.PublicKey.(*rsa.PublicKey)
	if !ok {
		return nil, &Failure{Message: "matching certificate does not contain an RSA public key"}
	}
	var lastDecryptErr error
	var fatalErr error
	tryPassphrase := func(passphrase []byte) (*Result, bool) {
		keys, err := blob.unlockWithPassphrase(passphrase)
		if err != nil {
			lastDecryptErr = err
			return nil, false
		}
		keyData, err := keyBlob.unwrap(keys.encryptionKey[:])
		if err != nil {
			lastDecryptErr = err
			return nil, false
		}
		privateKey, err := parseRSAPrivateKey(keyData)
		if err != nil {
			lastDecryptErr = err
			return nil, false
		}
		if !rsaPublicKeysEqual(certificateKey, &privateKey.PublicKey) {
			lastDecryptErr = E.New("private key does not match certificate")
			return nil, false
		}
		if err = privateKey.Validate(); err != nil {
			lastDecryptErr = err
			return nil, false
		}
		password, err := randomPassword()
		if err != nil {
			fatalErr = &Failure{Message: "cannot generate output password"}
			return nil, false
		}
		pkcs12Data, err := encodePKCS12(candidate.der, privateKey, candidate.certificate.Subject.CommonName, password)
		if err != nil {
			fatalErr = &Failure{Message: "cannot encode PKCS#12: " + err.Error()}
			return nil, false
		}
		return &Result{PKCS12: pkcs12Data, Password: password}, true
	}
	for _, password := range passwords {
		result, ok := tryPassphrase([]byte(password))
		if fatalErr != nil {
			return nil, fatalErr
		}
		if ok {
			return result, nil
		}
	}
	if isLoginKeychain {
		entropy, err := fetchProtectedEntropy(ctx, client, blob.salt, request.Password)
		if err != nil {
			if ctx.Err() != nil {
				return nil, ctx.Err()
			}
		} else {
			mac := hmac.New(sha256.New, entropy)
			mac.Write([]byte(request.Password))
			result, ok := tryPassphrase(mac.Sum(nil))
			if fatalErr != nil {
				return nil, fatalErr
			}
			if ok {
				return result, nil
			}
		}
	}
	if aclAllowsApplication(keyBlob.publicACL, "/usr/bin/security") {
		result, err := fallbackExport(ctx, client, keychain.path, candidate.fingerprint)
		if err == nil {
			return result, nil
		}
		return nil, err
	}
	message := "keychain could not be unlocked"
	if lastDecryptErr != nil {
		message += ": " + lastDecryptErr.Error()
	}
	return nil, &Failure{Message: message, KeychainLocked: true}
}

func fetchProtectedEntropy(ctx context.Context, client *sshClient, salt [keychainSaltLength]byte, password string) ([]byte, error) {
	fileName := strings.ToUpper(hex.EncodeToString(salt[:]))
	target := shellQuote("/var/db/SystemKeys/" + fileName)
	output, err := client.run(ctx, "/usr/bin/sudo -n /bin/cat "+target, nil, sshCommandTimeout)
	if err != nil && password != "" && ctx.Err() == nil {
		output, err = client.run(ctx, "/usr/bin/sudo -S -p '' /bin/cat "+target, strings.NewReader(password+"\n"), sshCommandTimeout)
	}
	if err != nil {
		return nil, err
	}
	var plist struct {
		Data string `xml:"data"`
	}
	if err = xml.Unmarshal(output, &plist); err != nil {
		return nil, err
	}
	entropy, err := base64.StdEncoding.DecodeString(strings.TrimSpace(plist.Data))
	if err != nil {
		return nil, err
	}
	if len(entropy) == 0 {
		return nil, E.New("protected entropy is empty")
	}
	return entropy, nil
}

func fallbackExport(ctx context.Context, client *sshClient, keychainPath string, fingerprint string) (*Result, error) {
	exportPassword, err := randomPassword()
	if err != nil {
		return nil, &Failure{Message: "cannot generate export password"}
	}
	command := "/usr/bin/security export -k " + shellQuote(keychainPath) + " -t identities -f pkcs12 -P " + shellQuote(exportPassword) + " < /dev/null"
	output, err := client.run(ctx, command, nil, exportCommandTimeout)
	if err != nil {
		if ctx.Err() != nil {
			return nil, ctx.Err()
		}
		return nil, &Failure{Message: "keychain could not be unlocked", KeychainLocked: true}
	}
	if len(output) == 0 {
		return nil, &Failure{Message: "keychain could not be unlocked", KeychainLocked: true}
	}
	certificateDER, privateKey, friendlyName, err := extractExportedIdentity(output, exportPassword, fingerprint)
	if err != nil {
		return nil, &Failure{Message: "cannot read exported identity: " + err.Error()}
	}
	password, err := randomPassword()
	if err != nil {
		return nil, &Failure{Message: "cannot generate output password"}
	}
	pkcs12Data, err := encodePKCS12(certificateDER, privateKey, friendlyName, password)
	if err != nil {
		return nil, &Failure{Message: "cannot encode PKCS#12: " + err.Error()}
	}
	return &Result{PKCS12: pkcs12Data, Password: password}, nil
}

func (c *sshClient) runChecked(ctx context.Context, command string, action string) ([]byte, error) {
	output, err := c.run(ctx, command, nil, sshCommandTimeout)
	if err != nil {
		if ctx.Err() != nil {
			return nil, ctx.Err()
		}
		return nil, commandError(ctx, err, action)
	}
	return output, nil
}

func commandError(ctx context.Context, err error, action string) error {
	if ctx.Err() != nil {
		return ctx.Err()
	}
	if errors.Is(err, context.DeadlineExceeded) {
		return &Failure{Message: action + " timed out"}
	}
	return &Failure{Message: action + " failed: " + err.Error()}
}

func parseKeychainList(output []byte) []string {
	var paths []string
	for line := range strings.SplitSeq(string(output), "\n") {
		line = strings.TrimSpace(line)
		if line == "" {
			continue
		}
		if unquoted, err := strconv.Unquote(line); err == nil {
			line = unquoted
		} else {
			line = strings.Trim(line, `"`)
		}
		if line != "" {
			paths = append(paths, line)
		}
	}
	return paths
}

func uniqueKeychainPaths(paths []string, loginKeychainPath string) []string {
	seen := make(map[string]struct{}, len(paths)+1)
	result := make([]string, 0, len(paths)+1)
	for _, keychainPath := range paths {
		if _, ok := seen[keychainPath]; ok {
			continue
		}
		seen[keychainPath] = struct{}{}
		result = append(result, keychainPath)
	}
	if _, ok := seen[loginKeychainPath]; !ok {
		result = append(result, loginKeychainPath)
	}
	return result
}

func parseValidIdentityFingerprints(output []byte) map[string]struct{} {
	result := make(map[string]struct{})
	for line := range strings.SplitSeq(string(output), "\n") {
		if strings.Contains(line, "(CSSMERR_") {
			continue
		}
		for field := range strings.FieldsSeq(line) {
			candidate := strings.Trim(field, `"`)
			if len(candidate) != 40 {
				continue
			}
			if _, err := hex.DecodeString(candidate); err != nil {
				continue
			}
			result[strings.ToUpper(candidate)] = struct{}{}
			break
		}
	}
	return result
}
