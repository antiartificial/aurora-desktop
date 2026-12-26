package dom

import (
	"bytes"
	"crypto/ed25519"
	"crypto/rand"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/pem"
	"math/big"
	"os"
	"path/filepath"
	"testing"
	"time"
)

func testCertificatePEM(t *testing.T) []byte {
	t.Helper()
	public, private, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	now := time.Now()
	template := &x509.Certificate{
		SerialNumber:          big.NewInt(1),
		Subject:               pkix.Name{CommonName: "ca-directory-test"},
		NotBefore:             now.Add(-time.Hour),
		NotAfter:              now.Add(time.Hour),
		IsCA:                  true,
		BasicConstraintsValid: true,
		KeyUsage:              x509.KeyUsageCertSign,
	}
	der, err := x509.CreateCertificate(rand.Reader, template, template, public, private)
	if err != nil {
		t.Fatal(err)
	}
	return pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der})
}

func TestBuildCABundleAddsOnlyValidatedCertificateBlocks(t *testing.T) {
	root := t.TempDir()
	dir := filepath.Join(root, "certs")
	if err := os.Mkdir(dir, 0o700); err != nil {
		t.Fatal(err)
	}
	cert := testCertificatePEM(t)
	privateKey := pem.EncodeToMemory(&pem.Block{Type: "PRIVATE KEY", Bytes: []byte("must-not-enter-domain")})
	if err := os.WriteFile(filepath.Join(dir, "deadbeef.0"), append(cert, privateKey...), 0o600); err != nil {
		t.Fatal(err)
	}
	// This filename is not an OpenSSL hash-directory entry and must not be read.
	if err := os.WriteFile(filepath.Join(dir, "unrelated.txt"), []byte("unrelated"), 0o600); err != nil {
		t.Fatal(err)
	}
	bundle := filepath.Join(root, "base.pem")
	if err := os.WriteFile(bundle, []byte("host bundle marker\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	target := filepath.Join(root, "runtime", "ca-bundle.pem")
	got, err := buildCABundle(bundle, []string{dir}, target)
	if err != nil {
		t.Fatal(err)
	}
	if got != target {
		t.Fatalf("bundle path = %q, want generated path %q", got, target)
	}
	data, err := os.ReadFile(target)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Contains(data, []byte("host bundle marker")) || !bytes.Contains(data, cert) {
		t.Fatalf("combined bundle is missing the base or validated CA certificate")
	}
	if bytes.Contains(data, []byte("PRIVATE KEY")) || bytes.Contains(data, []byte("must-not-enter-domain")) || bytes.Contains(data, []byte("unrelated")) {
		t.Fatal("non-certificate directory data was copied into the sandbox bundle")
	}
	st, err := os.Stat(target)
	if err != nil {
		t.Fatal(err)
	}
	if st.Mode().Perm() != 0o644 {
		t.Fatalf("generated bundle mode = %04o, want 0644 for the sandbox uid", st.Mode().Perm())
	}
}

func TestBuildCABundleLeavesBundleAloneWithoutValidHashEntries(t *testing.T) {
	root := t.TempDir()
	dir := filepath.Join(root, "certs")
	if err := os.Mkdir(dir, 0o700); err != nil {
		t.Fatal(err)
	}
	bundle := filepath.Join(root, "base.pem")
	if err := os.WriteFile(bundle, []byte("base"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "not-hashed.pem"), testCertificatePEM(t), 0o600); err != nil {
		t.Fatal(err)
	}
	got, err := buildCABundle(bundle, []string{dir}, filepath.Join(root, "runtime", "bundle.pem"))
	if err != nil {
		t.Fatal(err)
	}
	if got != bundle {
		t.Fatalf("bundle path = %q, want unchanged original %q", got, bundle)
	}
}
