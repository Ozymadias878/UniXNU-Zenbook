// Command usb-root writes root-windows.img for the Zenbook A14 USB drive on Windows, macOS or Linux.
//
//	usb-root OUTPUT          download, decrypt and write the image; run it again to resume
//	usb-root -verify OUTPUT  read a finished image back and check it
//	usb-root -key NAME       print the key of one system image (OS or SystemOS), as aea's -key-value takes it
//
// It produces the same bytes as build-usb-root.py, but streams the three system images straight from Apple's server, so
// it needs no space beyond the image itself. OUTPUT is the only file it creates (plus OUTPUT.partial and
// OUTPUT.progress while it runs). OUTPUT is allocated in one step, so on a freshly formatted drive it is contiguous.
package main

import (
	"bytes"
	"compress/flate"
	"crypto/sha256"
	"encoding/base64"
	"encoding/binary"
	"encoding/hex"
	"errors"
	"flag"
	"fmt"
	"io"
	"net/http"
	"os"
	"strconv"
	"strings"
	"sync"
	"time"

	"unixnu-zenbook-a14/usb-root/aea"
)

const (
	mib        = 1 << 20
	headerSize = 4096
	hashOffset = headerSize - sha256.Size
	blockSize  = 512
	step       = 16 * mib
	ipswURL    = "https://updates.cdn-apple.com/2026FallSeed/53df7654-4865-4259-8dae-30177b76f104/UniversalMac_27.3_26C5035r_Restore.ipsw"
)

// window is one system image. start and packed locate its member in the restore file. The key of an encrypted
// one comes from Apple when it is needed (key.go). The other is deflated.
type window struct {
	name          string
	start, packed int64
	size          int64
	sha256        string
	encrypted     bool
}

var windows = []window{
	{"OS", 4790822099, 11408506880, 14493417472,
		"40d8282eb8650da9b4d7437a981764c48d47ee4bdc5b8b362248f25ecbce0e70", true},
	{"SystemOS", 2005804121, 2483027968, 2917138432,
		"14330ed990fe7022114b10718f4defe3049d49b6e5d52fd3ac71a487541cd1f3", true},
	{"App", 1972692512, 33111538, 54525952,
		"797bb1e07e354e80e75d3be2658d8f586b343dbdc05cb93cb880e772ab0d23d1", false},
}

// layout returns the image header, the offset of each window and the total size, as build-usb-root.py lays them out.
func layout() (header []byte, offsets []int64, total int64) {
	header = make([]byte, headerSize)
	total = mib
	for index, w := range windows {
		offsets = append(offsets, total)
		entry := header[24+128*index:]
		copy(entry[:32], w.name)
		binary.LittleEndian.PutUint64(entry[32:], uint64(total))
		binary.LittleEndian.PutUint64(entry[40:], uint64(w.size))
		binary.LittleEndian.PutUint32(entry[48:], blockSize)
		binary.LittleEndian.PutUint32(entry[52:], 1)
		digest, err := hex.DecodeString(w.sha256)
		if err != nil {
			panic(err)
		}
		copy(entry[56:88], digest)
		total += (w.size + mib - 1) / mib * mib
	}
	copy(header, "SHNGROOT")
	binary.LittleEndian.PutUint32(header[8:], 1)
	binary.LittleEndian.PutUint32(header[12:], uint32(len(windows)))
	binary.LittleEndian.PutUint64(header[16:], uint64(total))
	digest := sha256.Sum256(header[:hashOffset])
	copy(header[hashOffset:], digest[:])
	return header, offsets, total
}

const (
	chunkSize = 8 * mib
	ahead     = 6
)

// remote reads one member of the restore file with HTTP range requests. It keeps the latest chunks and, once
// sequential is set, fetches the next ones in parallel.
type remote struct {
	start, size int64
	sequential  bool

	mu     sync.Mutex
	chunks map[int64]*chunk
}

type chunk struct {
	done chan struct{}
	data []byte
	err  error
}

var client = &http.Client{Timeout: 5 * time.Minute}

func fetch(start, size int64) ([]byte, error) {
	var last error
	for attempt := range 8 {
		if attempt > 0 {
			time.Sleep(time.Duration(attempt*attempt) * time.Second)
		}
		data, err := fetchOnce(start, size)
		if err == nil {
			return data, nil
		}
		last = err
	}
	return nil, fmt.Errorf("download failed: %w", last)
}

func fetchOnce(start, size int64) ([]byte, error) {
	request, err := http.NewRequest(http.MethodGet, ipswURL, nil)
	if err != nil {
		return nil, err
	}
	request.Header.Set("Range", fmt.Sprintf("bytes=%d-%d", start, start+size-1))
	response, err := client.Do(request)
	if err != nil {
		return nil, err
	}
	defer response.Body.Close()
	if response.StatusCode != http.StatusPartialContent {
		return nil, fmt.Errorf("Apple's server answered %s", response.Status)
	}
	data := make([]byte, size)
	if _, err := io.ReadFull(response.Body, data); err != nil {
		return nil, err
	}
	return data, nil
}

func (r *remote) get(index int64) *chunk {
	r.mu.Lock()
	defer r.mu.Unlock()
	last := index
	if r.sequential {
		last = min(index+ahead, (r.size-1)/chunkSize)
	}
	for i := index; i <= last; i++ {
		if r.chunks[i] != nil {
			continue
		}
		c := &chunk{done: make(chan struct{})}
		r.chunks[i] = c
		go func() {
			defer close(c.done)
			c.data, c.err = fetch(r.start+i*chunkSize, min(chunkSize, r.size-i*chunkSize))
		}()
	}
	for i := range r.chunks {
		if i < index-1 || i > last+1 {
			delete(r.chunks, i)
		}
	}
	return r.chunks[index]
}

func (r *remote) ReadAt(p []byte, offset int64) (int, error) {
	if offset < 0 {
		return 0, errors.New("negative offset")
	}
	done := 0
	for done < len(p) {
		if offset >= r.size {
			return done, io.EOF
		}
		// Reading the archive's index touches a few KiB in each cluster, so do not fetch whole chunks for it.
		if !r.sequential {
			size := min(int64(len(p)-done), r.size-offset)
			data, err := fetch(r.start+offset, size)
			if err != nil {
				return done, err
			}
			done += copy(p[done:], data)
			offset += size
			continue
		}
		c := r.get(offset / chunkSize)
		<-c.done
		if c.err != nil {
			return done, c.err
		}
		count := copy(p[done:], c.data[offset%chunkSize:])
		done += count
		offset += int64(count)
	}
	return done, nil
}

// open returns the plain image. Every segment of an encrypted image is authenticated as it is read.
func (w window) open() (io.ReaderAt, error) {
	source := &remote{start: w.start, size: w.packed, chunks: map[int64]*chunk{}}
	if !w.encrypted {
		source.sequential = true
		plain, err := io.ReadAll(io.LimitReader(flate.NewReader(io.NewSectionReader(source, 0, w.packed)), w.size+1))
		if err != nil {
			return nil, err
		}
		if int64(len(plain)) != w.size {
			return nil, fmt.Errorf("%s has an unexpected size", w.name)
		}
		return bytes.NewReader(plain), nil
	}
	key, err := imageKey(source)
	if err != nil {
		return nil, err
	}
	reader, err := aea.NewReader(source, w.packed, key)
	if err != nil {
		return nil, err
	}
	if reader.Size() != w.size {
		return nil, fmt.Errorf("%s has an unexpected size", w.name)
	}
	source.sequential = true
	return reader, nil
}

type meter struct {
	label       string
	total, from int64
	began, last time.Time
}

func newMeter(label string, from, total int64) *meter {
	return &meter{label: label, total: total, from: from, began: time.Now(), last: time.Now()}
}

func (m *meter) show(done int64) {
	if time.Since(m.last) < 10*time.Second && done < m.total {
		return
	}
	m.last = time.Now()
	speed := float64(done-m.from) / max(time.Since(m.began).Seconds(), 0.001)
	left := time.Duration(float64(m.total-done)/max(speed, 1)) * time.Second
	fmt.Printf("%s %5.1f%%  %.1f of %.1f GB  %.0f MB/s  %s left\n", m.label, 100*float64(done)/float64(m.total),
		float64(done)/1e9, float64(m.total)/1e9, speed/1e6, left.Round(time.Second))
}

func verify(path string) error {
	header, offsets, total := layout()
	file, err := os.Open(path)
	if err != nil {
		return err
	}
	defer file.Close()
	info, err := file.Stat()
	if err != nil {
		return err
	}
	if info.Size() != total {
		return fmt.Errorf("%s has %d bytes; expected %d", path, info.Size(), total)
	}
	head := make([]byte, headerSize)
	if _, err := file.ReadAt(head, 0); err != nil {
		return err
	}
	if !bytes.Equal(head, header) {
		return errors.New("the image header is wrong")
	}
	progress := newMeter("Checking", 0, total)
	buffer := make([]byte, 8*mib)
	for index, w := range windows {
		digest := sha256.New()
		for done := int64(0); done < w.size; {
			part := buffer[:min(int64(len(buffer)), w.size-done)]
			if _, err := file.ReadAt(part, offsets[index]+done); err != nil {
				return err
			}
			digest.Write(part)
			done += int64(len(part))
			progress.show(offsets[index] + done)
		}
		if hex.EncodeToString(digest.Sum(nil)) != w.sha256 {
			return fmt.Errorf("%s differs from its pinned digest", w.name)
		}
		fmt.Printf("%s matches its pinned digest\n", w.name)
	}
	return nil
}

// resumePoint returns how much of the partial image is safely written.
func resumePoint(progressPath string, header []byte) int64 {
	data, err := os.ReadFile(progressPath)
	if err != nil {
		return 0
	}
	fields := strings.Fields(string(data))
	if len(fields) != 2 || fields[0] != hex.EncodeToString(header[hashOffset:]) {
		return 0
	}
	done, err := strconv.ParseInt(fields[1], 10, 64)
	if err != nil || done < 0 {
		return 0
	}
	return done
}

func write(path string) error {
	if _, err := os.Stat(path); err == nil {
		return fmt.Errorf("%s already exists. Check it with -verify, or delete it to start over", path)
	}
	header, offsets, total := layout()
	partial, progressPath := path+".partial", path+".progress"
	file, err := os.OpenFile(partial, os.O_RDWR|os.O_CREATE, 0o644)
	if err != nil {
		return err
	}
	defer file.Close()
	info, err := file.Stat()
	if err != nil {
		return err
	}
	written := int64(0)
	if info.Size() == total {
		written = resumePoint(progressPath, header)
	}
	if err := file.Truncate(total); err != nil {
		return fmt.Errorf("could not reserve %.1f GB: %w", float64(total)/1e9, err)
	}
	if _, err := file.WriteAt(header, 0); err != nil {
		return err
	}
	if written > 0 {
		fmt.Printf("Resuming at %.1f GB\n", float64(written)/1e9)
	}

	progress := newMeter("Writing", max(written, mib), total)
	buffer := make([]byte, step)
	for index, w := range windows {
		end := offsets[index] + w.size
		if written >= end {
			continue
		}
		fmt.Printf("Opening %s on Apple's server\n", w.name)
		image, err := w.open()
		if err != nil {
			return fmt.Errorf("%s: %w", w.name, err)
		}
		for at := max(written, offsets[index]); at < end; {
			part := buffer[:min(step, end-at)]
			if _, err := image.ReadAt(part, at-offsets[index]); err != nil {
				return fmt.Errorf("%s: %w", w.name, err)
			}
			if _, err := file.WriteAt(part, at); err != nil {
				return err
			}
			at += int64(len(part))
			written = at
			if (at-offsets[index])%(16*step) == 0 || at == end {
				if err := file.Sync(); err != nil {
					return err
				}
				state := fmt.Sprintf("%x %d\n", header[hashOffset:], written)
				if err := os.WriteFile(progressPath, []byte(state), 0o644); err != nil {
					return err
				}
			}
			progress.show(at)
		}
	}
	if err := file.Sync(); err != nil {
		return err
	}
	if err := file.Close(); err != nil {
		return err
	}
	if err := verify(partial); err != nil {
		// Something on the drive differs from what was written, so none of it can be trusted.
		os.Remove(progressPath)
		return fmt.Errorf("%w. Run the command again to start over", err)
	}
	if err := os.Rename(partial, path); err != nil {
		return err
	}
	return os.Remove(progressPath)
}

// printKey prints the key of one encrypted system image.
func printKey(name string) error {
	for _, w := range windows {
		if w.name == name && w.encrypted {
			key, err := imageKey(&remote{start: w.start, size: w.packed, chunks: map[int64]*chunk{}})
			if err != nil {
				return err
			}
			fmt.Println("base64:" + base64.StdEncoding.EncodeToString(key))
			return nil
		}
	}
	return fmt.Errorf("there is no encrypted image called %s", name)
}

func main() {
	name := flag.String("key", "", "print the key of one system image and stop")
	check := flag.Bool("verify", false, "only check a finished image")
	flag.Parse()
	if *name != "" {
		if err := printKey(*name); err != nil {
			fmt.Fprintln(os.Stderr, "usb-root:", err)
			os.Exit(1)
		}
		return
	}
	if flag.NArg() != 1 {
		fmt.Fprintln(os.Stderr, "usage: usb-root [-verify] OUTPUT")
		os.Exit(2)
	}
	run := write
	if *check {
		run = verify
	}
	if err := run(flag.Arg(0)); err != nil {
		fmt.Fprintln(os.Stderr, "usb-root:", err)
		os.Exit(1)
	}
	fmt.Println("Done:", flag.Arg(0))
}
