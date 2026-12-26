package dom

import (
	"bytes"
	"crypto/x509"
	"encoding/pem"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"regexp"
)

const (
	maxCABundleBytes = 32 << 20
	maxCAEntryBytes  = 2 << 20
	maxCAEntries     = 4096
)

var opensslHashEntry = regexp.MustCompile(`(?i)^[0-9a-f]{8}\.[0-9]+$`)

// CABundleProvider hides host distribution-specific trust-store layout from
// domain setup. A future non-Linux adapter can provide its own implementation.
type CABundleProvider interface {
	BundlePath() string
}

// CADirectoryProvider optionally exposes explicitly configured CA directories.
// Keeping this separate preserves simple providers that only supply a bundle.
type CADirectoryProvider interface {
	BundleDirectories() []string
}

type hostCABundleProvider struct{}

// HostCABundle returns a canonical host CA bundle path, or an empty string when
// the host has no recognized bundle. Candidates cover common Linux layouts;
// symlink targets are resolved before bubblewrap binds the file.
func HostCABundle() string { return hostCABundleProvider{}.BundlePath() }

func (hostCABundleProvider) BundlePath() string {
	// Let operators handle custom and less common Linux layouts without coupling
	// the domain runner to a distribution's package or certificate commands.
	if configured := os.Getenv("AURORA_HOST_CA_BUNDLE"); configured != "" {
		return usableCABundle(configured)
	}
	// Respect the host's own trust configuration before probing conventional
	// distro paths. These are common knobs in NixOS, containers, and managed hosts.
	for _, key := range []string{"SSL_CERT_FILE", "CURL_CA_BUNDLE", "REQUESTS_CA_BUNDLE"} {
		if configured := os.Getenv(key); configured != "" {
			if path := usableCABundle(configured); path != "" {
				return path
			}
		}
	}
	for _, candidate := range []string{
		"/etc/ssl/cert.pem",
		"/etc/ssl/certs/ca-certificates.crt",
		"/etc/pki/tls/certs/ca-bundle.crt",
		"/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
		"/etc/ssl/ca-bundle.pem",
		"/etc/ssl/certs/ca-bundle.crt",
		"/var/lib/ca-certificates/ca-bundle.pem",
	} {
		if path := usableCABundle(candidate); path != "" {
			return path
		}
	}
	return ""
}

// BundleDirectories returns usable directories explicitly selected by the host.
// It intentionally does not guess distribution paths: the standard public CA
// directories are mounted separately, while custom stores must be operator-set.
// The count is bounded so a hostile or malformed environment cannot add an
// unbounded number of mounts to every sandbox.
func (hostCABundleProvider) BundleDirectories() []string {
	configured := os.Getenv("SSL_CERT_DIR")
	if configured == "" {
		return nil
	}
	const maxDirectories = 8
	seen := make(map[string]struct{})
	var dirs []string
	for _, candidate := range filepath.SplitList(configured) {
		if candidate == "" {
			continue
		}
		abs, err := filepath.Abs(candidate)
		if err != nil {
			continue
		}
		path, err := filepath.EvalSymlinks(abs)
		if err != nil {
			continue
		}
		st, err := os.Stat(path)
		if err != nil || !st.IsDir() {
			continue
		}
		if _, ok := seen[path]; ok {
			continue
		}
		seen[path] = struct{}{}
		dirs = append(dirs, path)
		if len(dirs) == maxDirectories {
			break
		}
	}
	return dirs
}

func usableCABundle(candidate string) string {
	path, err := filepath.EvalSymlinks(candidate)
	if err != nil {
		return ""
	}
	st, err := os.Stat(path)
	if err != nil || !st.Mode().IsRegular() || st.Size() == 0 {
		return ""
	}
	return path
}

// buildCABundle adds certificate blocks from explicitly configured OpenSSL hash
// directories to the host bundle. Some clients (including curl builds used by
// supported Linux distributions) do not reliably load SSL_CERT_DIR when a
// bundle file is also configured, so expose the same roots through the common
// file path as well. Only bounded, parsed CERTIFICATE PEM blocks are copied;
// private keys and unrelated directory contents never enter the sandbox bundle.
func buildCABundle(bundle string, dirs []string, target string) (string, error) {
	if len(dirs) == 0 {
		return bundle, nil
	}
	var out bytes.Buffer
	if bundle != "" {
		base, err := readCABundleFile(bundle, maxCABundleBytes)
		if err != nil {
			return bundle, err
		}
		out.Write(base)
		if len(base) > 0 && base[len(base)-1] != '\n' {
			out.WriteByte('\n')
		}
	}
	added, entries := 0, 0
	for _, dir := range dirs {
		listed, err := os.ReadDir(dir)
		if err != nil {
			return bundle, fmt.Errorf("read CA directory %q: %w", dir, err)
		}
		for _, entry := range listed {
			if !opensslHashEntry.MatchString(entry.Name()) {
				continue
			}
			entries++
			if entries > maxCAEntries {
				return bundle, fmt.Errorf("CA directories contain more than %d hashed entries", maxCAEntries)
			}
			path := filepath.Join(dir, entry.Name())
			resolved, err := filepath.EvalSymlinks(path)
			if err != nil {
				continue
			}
			data, err := readCABundleFile(resolved, maxCAEntryBytes)
			if err != nil {
				continue
			}
			certs := certificatePEMBlocks(data)
			for _, cert := range certs {
				if out.Len()+len(cert) > maxCABundleBytes {
					return bundle, fmt.Errorf("combined CA bundle exceeds %d bytes", maxCABundleBytes)
				}
				out.Write(cert)
				added++
			}
		}
	}
	if added == 0 {
		return bundle, nil
	}
	if err := os.MkdirAll(filepath.Dir(target), 0o700); err != nil {
		return bundle, err
	}
	tmp, err := os.CreateTemp(filepath.Dir(target), ".ca-bundle-*.pem")
	if err != nil {
		return bundle, err
	}
	tmpName := tmp.Name()
	defer os.Remove(tmpName)
	if _, err := io.Copy(tmp, &out); err != nil {
		tmp.Close()
		return bundle, err
	}
	if err := tmp.Chmod(0o644); err != nil {
		tmp.Close()
		return bundle, err
	}
	if err := tmp.Close(); err != nil {
		return bundle, err
	}
	if err := os.Rename(tmpName, target); err != nil {
		return bundle, err
	}
	return target, nil
}

func readCABundleFile(path string, limit int64) ([]byte, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	st, err := f.Stat()
	if err != nil {
		return nil, err
	}
	if !st.Mode().IsRegular() || st.Size() < 0 || st.Size() > limit {
		return nil, errors.New("not a regular CA file within the size limit")
	}
	data, err := io.ReadAll(io.LimitReader(f, limit+1))
	if err != nil {
		return nil, err
	}
	if int64(len(data)) > limit {
		return nil, errors.New("CA file exceeds size limit")
	}
	return data, nil
}

func certificatePEMBlocks(data []byte) [][]byte {
	var out [][]byte
	remaining := data
	for len(remaining) > 0 {
		trimmed := bytes.TrimSpace(remaining)
		if len(trimmed) == 0 {
			break
		}
		block, rest := pem.Decode(trimmed)
		if block == nil {
			break
		}
		if block.Type == "CERTIFICATE" {
			if certs, err := x509.ParseCertificates(block.Bytes); err == nil && len(certs) > 0 {
				for _, cert := range certs {
					encoded := pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: cert.Raw})
					if len(encoded) > 0 {
						out = append(out, encoded)
					}
				}
			}
		}
		if len(rest) == len(trimmed) {
			break
		}
		remaining = rest
	}
	return out
}
