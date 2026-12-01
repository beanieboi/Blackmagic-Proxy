// bmtool: dry-run harness for the bm-proxy firmware (stdlib only).
//
//	bmtool mockcam [-addr 192.168.7.2]            fake camera REST API on :80 and :443
//	bmtool check   [-host 192.168.4.1]            exercise the proxy end to end
//	bmtool ota     [-host 192.168.4.1] image.bin  push firmware over WiFi
//	bmtool stress  [-host 192.168.4.1] [-soak 60s] abort/half-close/overflow/idle/soak phases
package main

import (
	"bytes"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"log"
	"math/big"
	"net"
	"net/http"
	"os"
	"strconv"
	"strings"
	"sync"
	"time"
)

func main() {
	if len(os.Args) < 2 {
		fmt.Fprintln(os.Stderr, "usage: bmtool mockcam|check|ota|stress [flags]")
		os.Exit(2)
	}
	args := os.Args[2:]
	switch os.Args[1] {
	case "mockcam":
		mockcam(args)
	case "check":
		check(args)
	case "ota":
		ota(args)
	case "stress":
		stress(args)
	default:
		fmt.Fprintln(os.Stderr, "unknown command", os.Args[1])
		os.Exit(2)
	}
}

// ---------------------------------------------------------------- mockcam

const certCN = "bmtool-mockcam"

func mockcam(args []string) {
	fs := flag.NewFlagSet("mockcam", flag.ExitOnError)
	addr := fs.String("addr", "192.168.7.2", "address to bind (the USB NIC's address)")
	fs.Parse(args)

	var mu sync.Mutex
	recording := false
	api := http.NewServeMux()
	writeJSON := func(w http.ResponseWriter, v any) {
		w.Header().Set("Content-Type", "application/json")
		json.NewEncoder(w).Encode(v)
	}
	api.HandleFunc("GET /control/api/v1/system", func(w http.ResponseWriter, r *http.Request) {
		writeJSON(w, map[string]any{
			"deviceName": "mockcam", "productName": "Blackmagic Micro Studio Camera 4K G2 (mock)",
			"softwareVersion": "0.0-mock",
			"codecFormat":     map[string]string{"codec": "H.264", "container": "MP4"},
			"videoFormat":     map[string]any{"name": "2160p30", "frameRate": "30", "interlaced": false},
		})
	})
	api.HandleFunc("GET /control/api/v1/transports/0/record", func(w http.ResponseWriter, r *http.Request) {
		mu.Lock()
		defer mu.Unlock()
		writeJSON(w, map[string]bool{"recording": recording})
	})
	api.HandleFunc("PUT /control/api/v1/transports/0/record", func(w http.ResponseWriter, r *http.Request) {
		var req struct {
			Recording *bool `json:"recording"`
		}
		if json.NewDecoder(r.Body).Decode(&req) != nil || req.Recording == nil {
			http.Error(w, "bad request", http.StatusBadRequest)
			return
		}
		mu.Lock()
		recording = *req.Recording
		mu.Unlock()
		w.WriteHeader(http.StatusNoContent)
	})
	// long-lived connection, stands in for the notification websocket
	api.HandleFunc("GET /stream", func(w http.ResponseWriter, r *http.Request) {
		secs, _ := strconv.Atoi(r.URL.Query().Get("s"))
		f := w.(http.Flusher)
		for i := 0; i < secs; i++ {
			fmt.Fprintf(w, "tick %d\n", i)
			f.Flush()
			select {
			case <-time.After(time.Second):
			case <-r.Context().Done():
				return
			}
		}
	})
	// throughput test
	api.HandleFunc("GET /bulk", func(w http.ResponseWriter, r *http.Request) {
		kb, _ := strconv.Atoi(r.URL.Query().Get("kb"))
		w.Header().Set("Content-Length", strconv.Itoa(kb*1024))
		chunk := bytes.Repeat([]byte{'x'}, 1024)
		for i := 0; i < kb; i++ {
			if _, err := w.Write(chunk); err != nil {
				return
			}
		}
	})
	logged := http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		log.Printf("%s %s %s (from %s, tls=%v)", r.Proto, r.Method, r.URL, r.RemoteAddr, r.TLS != nil)
		api.ServeHTTP(w, r)
	})

	go func() {
		log.Printf("mockcam http  on %s:80", *addr)
		log.Fatal(http.ListenAndServe(net.JoinHostPort(*addr, "80"), logged))
	}()
	srv := &http.Server{
		Addr:      net.JoinHostPort(*addr, "443"),
		Handler:   logged,
		TLSConfig: &tls.Config{Certificates: []tls.Certificate{selfSigned()}},
	}
	log.Printf("mockcam https on %s:443 (CN=%s)", *addr, certCN)
	log.Fatal(srv.ListenAndServeTLS("", ""))
}

func selfSigned() tls.Certificate {
	key, _ := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	tmpl := &x509.Certificate{
		SerialNumber: big.NewInt(1),
		Subject:      pkix.Name{CommonName: certCN},
		NotBefore:    time.Now().Add(-time.Hour),
		NotAfter:     time.Now().Add(24 * time.Hour),
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, tmpl, &key.PublicKey, key)
	if err != nil {
		log.Fatal(err)
	}
	return tls.Certificate{Certificate: [][]byte{der}, PrivateKey: key}
}

// ---------------------------------------------------------------- check

func check(args []string) {
	fs := flag.NewFlagSet("check", flag.ExitOnError)
	host := fs.String("host", "192.168.4.1", "proxy WiFi address")
	streamSecs := fs.Int("stream", 15, "seconds for the long-lived connection test")
	fs.Parse(args)

	base := "http://" + *host
	api := base + "/control/api/v1"
	var seenCN string
	cl := &http.Client{Timeout: 30 * time.Second, Transport: &http.Transport{
		TLSClientConfig: &tls.Config{
			InsecureSkipVerify: true,
			VerifyConnection: func(cs tls.ConnectionState) error {
				seenCN = cs.PeerCertificates[0].Subject.CommonName
				return nil
			},
		},
		MaxConnsPerHost: 0,
	}}

	failed := 0
	step := func(name string, fn func() error) {
		t := time.Now()
		err := fn()
		status := "ok  "
		if err != nil {
			status = "FAIL"
			failed++
		}
		fmt.Printf("%s %-34s %6.0fms", status, name, float64(time.Since(t).Microseconds())/1000)
		if err != nil {
			fmt.Printf("  %v", err)
		}
		fmt.Println()
	}
	get := func(url string) ([]byte, error) {
		resp, err := cl.Get(url)
		if err != nil {
			return nil, err
		}
		defer resp.Body.Close()
		b, err := io.ReadAll(resp.Body)
		if resp.StatusCode != 200 {
			return b, fmt.Errorf("HTTP %d", resp.StatusCode)
		}
		return b, err
	}
	putRecord := func(on bool) error {
		req, _ := http.NewRequest("PUT", api+"/transports/0/record", strings.NewReader(fmt.Sprintf(`{"recording":%v}`, on)))
		req.Header.Set("Content-Type", "application/json")
		resp, err := cl.Do(req)
		if err != nil {
			return err
		}
		resp.Body.Close()
		if resp.StatusCode != 204 {
			return fmt.Errorf("HTTP %d", resp.StatusCode)
		}
		return nil
	}
	getRecord := func() (bool, error) {
		b, err := get(api + "/transports/0/record")
		if err != nil {
			return false, err
		}
		var v struct{ Recording bool }
		return v.Recording, json.Unmarshal(b, &v)
	}

	step("proxy status :8080", func() error {
		b, err := get(fmt.Sprintf("http://%s:8080/status", *host))
		if err == nil {
			fmt.Printf("     %s", b)
		}
		return err
	})
	step("GET /system", func() error {
		b, err := get(api + "/system")
		if err != nil {
			return err
		}
		var v struct{ ProductName string }
		if err := json.Unmarshal(b, &v); err != nil || v.ProductName == "" {
			return fmt.Errorf("unexpected body %q", b)
		}
		return nil
	})
	step("PUT record=true, GET", func() error {
		if err := putRecord(true); err != nil {
			return err
		}
		if on, err := getRecord(); err != nil || !on {
			return fmt.Errorf("recording=%v err=%v", on, err)
		}
		return nil
	})
	step("PUT record=false, GET", func() error {
		if err := putRecord(false); err != nil {
			return err
		}
		if on, err := getRecord(); err != nil || on {
			return fmt.Errorf("recording=%v err=%v", on, err)
		}
		return nil
	})
	step("HTTPS end-to-end (cert from camera)", func() error {
		if _, err := get("https://" + *host + "/control/api/v1/system"); err != nil {
			return err
		}
		if seenCN != certCN {
			return fmt.Errorf("peer cert CN %q, want %q", seenCN, certCN)
		}
		return nil
	})
	step("24 parallel requests (12 slots)", func() error {
		var wg sync.WaitGroup
		errs := make(chan error, 24)
		for i := 0; i < 24; i++ {
			wg.Add(1)
			go func() {
				defer wg.Done()
				// fresh connection each, to actually exercise the slot limit
				c := &http.Client{Timeout: 30 * time.Second, Transport: &http.Transport{DisableKeepAlives: true}}
				resp, err := c.Get(api + "/system")
				if err == nil {
					io.Copy(io.Discard, resp.Body)
					resp.Body.Close()
					if resp.StatusCode != 200 {
						err = fmt.Errorf("HTTP %d", resp.StatusCode)
					}
				}
				errs <- err
			}()
		}
		wg.Wait()
		close(errs)
		n := 0
		var first error
		for err := range errs {
			if err != nil {
				n++
				if first == nil {
					first = err
				}
			}
		}
		if n > 0 {
			return fmt.Errorf("%d/24 failed, first: %v", n, first)
		}
		return nil
	})
	step(fmt.Sprintf("long-lived stream %ds", *streamSecs), func() error {
		b, err := get(fmt.Sprintf("%s/stream?s=%d", base, *streamSecs))
		if err != nil {
			return err
		}
		if got := bytes.Count(b, []byte("\n")); got != *streamSecs {
			return fmt.Errorf("got %d ticks", got)
		}
		return nil
	})
	step("throughput 2 MiB", func() error {
		t := time.Now()
		b, err := get(base + "/bulk?kb=2048")
		if err != nil {
			return err
		}
		if len(b) != 2048*1024 {
			return fmt.Errorf("short read %d", len(b))
		}
		fmt.Printf("     %.2f Mbit/s\n", float64(len(b)*8)/time.Since(t).Seconds()/1e6)
		return nil
	})
	if failed > 0 {
		fmt.Printf("%d step(s) failed\n", failed)
		os.Exit(1)
	}
	fmt.Println("all ok")
}

// ---------------------------------------------------------------- ota

func ota(args []string) {
	fs := flag.NewFlagSet("ota", flag.ExitOnError)
	host := fs.String("host", "192.168.4.1", "proxy address")
	fs.Parse(args)
	path := "build/bm-proxy.bin"
	if fs.NArg() > 0 {
		path = fs.Arg(0)
	}
	img, err := os.ReadFile(path)
	if err != nil {
		log.Fatal(err)
	}
	status := func() string {
		c := &http.Client{Timeout: 3 * time.Second}
		resp, err := c.Get(fmt.Sprintf("http://%s:8080/status", *host))
		if err != nil {
			return ""
		}
		defer resp.Body.Close()
		var v struct{ Firmware string }
		json.NewDecoder(resp.Body).Decode(&v)
		return v.Firmware
	}
	before := status()
	fmt.Printf("running: %s\nuploading %s (%d bytes)\n", before, path, len(img))
	c := &http.Client{Timeout: 5 * time.Minute}
	t := time.Now()
	resp, err := c.Post(fmt.Sprintf("http://%s:8080/ota", *host), "application/octet-stream", bytes.NewReader(img))
	if err != nil {
		log.Fatal(err)
	}
	body, _ := io.ReadAll(resp.Body)
	resp.Body.Close()
	fmt.Printf("HTTP %d in %.1fs: %s", resp.StatusCode, time.Since(t).Seconds(), body)
	if resp.StatusCode != 200 {
		os.Exit(1)
	}
	for deadline := time.Now().Add(60 * time.Second); time.Now().Before(deadline); time.Sleep(2 * time.Second) {
		if s := status(); s != "" && s != before {
			fmt.Printf("now running: %s\n", s)
			return
		}
	}
	log.Fatal("device did not come back with a new image within 60s")
}
