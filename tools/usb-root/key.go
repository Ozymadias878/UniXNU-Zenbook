package main

import (
	"crypto/ecdh"
	"crypto/hpke"
	"crypto/x509"
	"encoding/binary"
	"encoding/json"
	"encoding/pem"
	"errors"
	"fmt"
	"io"
	"net/http"
	"strings"
	"time"
)

// Apple's key server. The address of an image's own key is in the image's header.
const keyServer = "https://wkms-public.apple.com/"

// authData reads the named entries in the header of an encrypted image: the size of an entry with its own four bytes,
// a name, a zero byte, and the value.
func authData(image io.ReaderAt) (map[string]string, error) {
	head := make([]byte, 12)
	if _, err := image.ReadAt(head, 0); err != nil {
		return nil, err
	}
	size := binary.LittleEndian.Uint32(head[8:])
	if string(head[:4]) != "AEA1" || size > mib {
		return nil, errors.New("not an encrypted image")
	}
	data := make([]byte, size)
	if _, err := image.ReadAt(data, int64(len(head))); err != nil {
		return nil, err
	}
	entries := map[string]string{}
	for len(data) >= 4 {
		size := binary.LittleEndian.Uint32(data)
		if size < 4 || int64(size) > int64(len(data)) {
			return nil, errors.New("the image's header is damaged")
		}
		name, value, _ := strings.Cut(string(data[4:size]), "\x00")
		entries[name] = value
		data = data[size:]
	}
	return entries, nil
}

// imageKey asks Apple's server for the private key that unwraps the image's key, as macOS does for a restore image.
func imageKey(image io.ReaderAt) ([]byte, error) {
	entries, err := authData(image)
	if err != nil {
		return nil, err
	}
	var wrapped struct {
		Sender []byte `json:"enc-request"`
		Key    []byte `json:"wrapped-key"`
	}
	if err := json.Unmarshal([]byte(entries["com.apple.wkms.fcs-response"]), &wrapped); err != nil {
		return nil, fmt.Errorf("the image's header has no wrapped key: %w", err)
	}
	address := entries["com.apple.wkms.fcs-key-url"]
	if !strings.HasPrefix(address, keyServer) {
		return nil, fmt.Errorf("unexpected key address %q", address)
	}
	text, err := download(address)
	if err != nil {
		return nil, fmt.Errorf("could not get the image's key from Apple: %w", err)
	}
	block, _ := pem.Decode(text)
	if block == nil {
		return nil, errors.New("Apple's server sent no key")
	}
	parsed, err := x509.ParsePKCS8PrivateKey(block.Bytes)
	if err != nil {
		return nil, err
	}
	pair, ok := parsed.(interface {
		ECDH() (*ecdh.PrivateKey, error)
	})
	if !ok {
		return nil, errors.New("Apple's server sent another kind of key")
	}
	private, err := pair.ECDH()
	if err != nil {
		return nil, err
	}
	receiver, err := hpke.NewDHKEMPrivateKey(private)
	if err != nil {
		return nil, err
	}
	recipient, err := hpke.NewRecipient(wrapped.Sender, receiver, hpke.HKDFSHA256(), hpke.AES256GCM(), nil)
	if err != nil {
		return nil, err
	}
	return recipient.Open(nil, wrapped.Key)
}

func download(address string) (data []byte, err error) {
	for attempt := range 5 {
		time.Sleep(time.Duration(attempt*attempt) * time.Second)
		if data, err = downloadOnce(address); err == nil {
			return data, nil
		}
	}
	return nil, err
}

func downloadOnce(address string) ([]byte, error) {
	response, err := client.Get(address)
	if err != nil {
		return nil, err
	}
	defer response.Body.Close()
	if response.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("the server answered %s", response.Status)
	}
	return io.ReadAll(io.LimitReader(response.Body, 64<<10))
}
