package main

import (
	"bytes"
	"crypto/ecdh"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/hpke"
	"crypto/rand"
	"crypto/x509"
	"encoding/binary"
	"encoding/json"
	"encoding/pem"
	"io"
	"net/http"
	"strings"
	"testing"
)

type answer func(*http.Request) (*http.Response, error)

func (a answer) RoundTrip(r *http.Request) (*http.Response, error) { return a(r) }

// testImage makes the header of an encrypted image as Apple's look, whose key is wrapped for a new private key.
func testImage(t *testing.T, address string, key []byte) (image, private []byte) {
	t.Helper()
	pair, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	der, err := x509.MarshalPKCS8PrivateKey(pair)
	if err != nil {
		t.Fatal(err)
	}
	private = pem.EncodeToMemory(&pem.Block{Type: "PRIVATE KEY", Bytes: der})
	var exchange *ecdh.PublicKey
	if exchange, err = pair.PublicKey.ECDH(); err != nil {
		t.Fatal(err)
	}
	public, err := hpke.NewDHKEMPublicKey(exchange)
	if err != nil {
		t.Fatal(err)
	}
	sender, seal, err := hpke.NewSender(public, hpke.HKDFSHA256(), hpke.AES256GCM(), nil)
	if err != nil {
		t.Fatal(err)
	}
	wrapped, err := seal.Seal(nil, key)
	if err != nil {
		t.Fatal(err)
	}
	response, _ := json.Marshal(map[string][]byte{"enc-request": sender, "wrapped-key": wrapped})
	var data []byte
	for _, entry := range []string{"com.apple.wkms.url\x00https://example.invalid",
		"com.apple.wkms.fcs-response\x00" + string(response), "com.apple.wkms.fcs-key-url\x00" + address} {
		data = binary.LittleEndian.AppendUint32(data, uint32(len(entry)+4))
		data = append(data, entry...)
	}
	image = append([]byte("AEA1\x01\x00\x00\x00"), binary.LittleEndian.AppendUint32(nil, uint32(len(data)))...)
	return append(image, data...), private
}

func TestImageKey(t *testing.T) {
	key := bytes.Repeat([]byte{7}, 32)
	image, private := testImage(t, keyServer+"fcs-keys/test", key)
	defer func(old http.RoundTripper) { client.Transport = old }(client.Transport)
	client.Transport = answer(func(r *http.Request) (*http.Response, error) {
		if r.URL.String() != keyServer+"fcs-keys/test" {
			t.Errorf("asked %s", r.URL)
		}
		return &http.Response{StatusCode: http.StatusOK, Body: io.NopCloser(bytes.NewReader(private))}, nil
	})
	got, err := imageKey(bytes.NewReader(image))
	if err != nil || !bytes.Equal(got, key) {
		t.Fatalf("got %x, %v", got, err)
	}

	other, _ := testImage(t, "https://example.invalid/key", key)
	if _, err := imageKey(bytes.NewReader(other)); err == nil || !strings.Contains(err.Error(), "address") {
		t.Fatalf("a key from another server was not refused: %v", err)
	}
	image[12] = 0xff
	if _, err := imageKey(bytes.NewReader(image)); err == nil {
		t.Fatal("a damaged header was not refused")
	}
}
