package main

// bmtool stress: abuse the relay in ways `check` doesn't, and verify the device
// neither reboots nor leaks relay slots afterwards.

import (
	"bufio"
	"crypto/tls"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"net"
	"net/http"
	"strings"
	"sync"
	"sync/atomic"
	"time"
)

type devStatus struct {
	Uptime      int64  `json:"uptime_s"`
	ResetReason string `json:"reset_reason"`
	MinFreeHeap int64  `json:"min_free_heap"`
	FreeHeap    int64  `json:"free_heap"`
	FreeInt     int64  `json:"free_internal"`
	MinFreeInt  int64  `json:"min_free_internal"`
	Coredump    int64  `json:"coredump_bytes"`
	Relay       struct {
		Active int   `json:"active"`
		Total  int64 `json:"total"`
	} `json:"relay"`
	USB struct {
		RxDrop int64 `json:"rx_drop"`
		TxDrop int64 `json:"tx_drop"`
	} `json:"usb"`
}

func stress(args []string) {
	fs := flag.NewFlagSet("stress", flag.ExitOnError)
	host := fs.String("host", "192.168.4.1", "proxy WiFi address")
	soak := fs.Duration("soak", 60*time.Second, "duration of the mixed-traffic soak phase")
	only := fs.String("only", "", "comma-separated phases to run (abort,halfclose,overflow,idle,soak)")
	fs.Parse(args)

	status := func() (devStatus, error) {
		var s devStatus
		cl := &http.Client{Timeout: 5 * time.Second}
		resp, err := cl.Get("http://" + *host + ":8080/status")
		if err != nil {
			return s, err
		}
		defer resp.Body.Close()
		return s, json.NewDecoder(resp.Body).Decode(&s)
	}
	waitIdle := func(d time.Duration) (devStatus, error) {
		deadline := time.Now().Add(d)
		for {
			s, err := status()
			if err == nil && s.Relay.Active == 0 {
				return s, nil
			}
			if time.Now().After(deadline) {
				if err == nil {
					err = fmt.Errorf("%d relay connections still active after %v", s.Relay.Active, d)
				}
				return s, err
			}
			time.Sleep(500 * time.Millisecond)
		}
	}

	start, err := status()
	if err != nil {
		fmt.Println("FAIL device status:", err)
		return
	}
	fmt.Printf("device up %ds, free heap %d, min %d, relay total %d\n",
		start.Uptime, start.FreeHeap, start.MinFreeHeap, start.Relay.Total)

	want := func(name string) bool {
		return *only == "" || strings.Contains(","+*only+",", ","+name+",")
	}
	failed := 0
	phase := func(name string, fn func() error) {
		if !want(name) {
			return
		}
		t := time.Now()
		err := fn()
		s, serr := waitIdle(20 * time.Second)
		switch {
		case err == nil && serr != nil:
			err = serr
		case err == nil && s.Uptime < start.Uptime:
			err = fmt.Errorf("device rebooted (reset reason %s)", s.ResetReason)
		}
		st := "ok  "
		if err != nil {
			st = "FAIL"
			failed++
		}
		fmt.Printf("%s %-10s %6.1fs  internal %d/min %d  relay total %d", st, name, time.Since(t).Seconds(),
			s.FreeInt, s.MinFreeInt, s.Relay.Total)
		if err != nil {
			fmt.Printf("  %v", err)
		}
		fmt.Println()
	}
	addr := net.JoinHostPort(*host, "80")
	request := func(c net.Conn, path string) error {
		_, err := fmt.Fprintf(c, "GET %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n", path, *host)
		return err
	}

	// clients that vanish mid-stream with RST: workers must notice and free their slot
	phase("abort", func() error {
		var wg sync.WaitGroup
		var errs atomic.Int32
		for i := 0; i < 30; i++ {
			wg.Add(1)
			go func() {
				defer wg.Done()
				c, err := net.DialTimeout("tcp", addr, 10*time.Second)
				if err != nil {
					errs.Add(1)
					return
				}
				request(c, "/stream?s=30")
				c.SetReadDeadline(time.Now().Add(10 * time.Second))
				bufio.NewReader(c).ReadString('\n')
				c.(*net.TCPConn).SetLinger(0) // RST instead of FIN
				c.Close()
			}()
			time.Sleep(50 * time.Millisecond)
		}
		wg.Wait()
		if n := errs.Load(); n > 0 {
			return fmt.Errorf("%d dials failed", n)
		}
		return nil
	})

	// client half-closes after the request (nc -N style): the response must still arrive
	phase("halfclose", func() error {
		for i := 0; i < 10; i++ {
			c, err := net.DialTimeout("tcp", addr, 10*time.Second)
			if err != nil {
				return err
			}
			request(c, "/control/api/v1/system")
			c.(*net.TCPConn).CloseWrite()
			c.SetReadDeadline(time.Now().Add(15 * time.Second))
			b, err := io.ReadAll(c)
			c.Close()
			if err != nil || !strings.Contains(string(b), "200 OK") || !strings.Contains(string(b), "mockcam") {
				return fmt.Errorf("try %d: got %d bytes, err %v", i, len(b), err)
			}
		}
		return nil
	})

	// more concurrent long connections than relay slots: excess must queue, not fail
	phase("overflow", func() error {
		var wg sync.WaitGroup
		var bad atomic.Int32
		var first atomic.Value
		cl := &http.Client{Timeout: 90 * time.Second, Transport: &http.Transport{DisableKeepAlives: true}}
		for i := 0; i < 30; i++ {
			wg.Add(1)
			go func() {
				defer wg.Done()
				resp, err := cl.Get("http://" + addr + "/stream?s=4")
				if err == nil {
					_, err = io.Copy(io.Discard, resp.Body)
					resp.Body.Close()
				}
				if err != nil {
					bad.Add(1)
					first.CompareAndSwap(nil, err.Error())
				}
			}()
		}
		wg.Wait()
		if n := bad.Load(); n > 0 {
			return fmt.Errorf("%d/30 failed, first: %v", n, first.Load())
		}
		return nil
	})

	// idle clients occupying every slot: does anyone else still get through?
	phase("idle", func() error {
		var idle []net.Conn
		defer func() {
			for _, c := range idle {
				c.Close()
			}
		}()
		for i := 0; i < 12; i++ {
			c, err := net.DialTimeout("tcp", addr, 10*time.Second)
			if err != nil {
				return err
			}
			idle = append(idle, c)
		}
		time.Sleep(time.Second)
		cl := &http.Client{Timeout: 15 * time.Second, Transport: &http.Transport{DisableKeepAlives: true}}
		resp, err := cl.Get("http://" + addr + "/control/api/v1/system")
		if err != nil {
			return fmt.Errorf("12 idle clients starve the relay: %v", err)
		}
		resp.Body.Close()
		return nil
	})

	// mixed traffic for a while
	phase("soak", func() error {
		tr := &http.Transport{TLSClientConfig: &tls.Config{InsecureSkipVerify: true}, MaxIdleConnsPerHost: 4}
		cl := &http.Client{Timeout: 30 * time.Second, Transport: tr}
		defer tr.CloseIdleConnections()
		paths := []string{
			"http://" + addr + "/control/api/v1/system",
			"https://" + addr[:len(addr)-3] + ":443/control/api/v1/system",
			"http://" + addr + "/bulk?kb=64",
			"http://" + addr + "/control/api/v1/transports/0/record",
		}
		stop := time.Now().Add(*soak)
		var wg sync.WaitGroup
		var reqs, bad atomic.Int64
		var first atomic.Value
		for w := 0; w < 4; w++ {
			wg.Add(1)
			go func(w int) {
				defer wg.Done()
				for i := w; time.Now().Before(stop); i++ {
					resp, err := cl.Get(paths[i%len(paths)])
					if err == nil {
						_, err = io.Copy(io.Discard, resp.Body)
						resp.Body.Close()
						if err == nil && resp.StatusCode != 200 {
							err = fmt.Errorf("HTTP %d", resp.StatusCode)
						}
					}
					reqs.Add(1)
					if err != nil {
						bad.Add(1)
						first.CompareAndSwap(nil, err.Error())
					}
				}
			}(w)
		}
		wg.Wait()
		fmt.Printf("     soak: %d requests, %d failed\n", reqs.Load(), bad.Load())
		if bad.Load() > 0 {
			return errors.New(fmt.Sprint("first failure: ", first.Load()))
		}
		return nil
	})

	end, err := status()
	if err != nil {
		fmt.Println("FAIL device status at end:", err)
		failed++
	} else {
		fmt.Printf("device up %ds (reset reason %s), coredump %d bytes, usb rx_drop %d tx_drop %d\n",
			end.Uptime, end.ResetReason, end.Coredump, end.USB.RxDrop, end.USB.TxDrop)
		if end.Uptime < start.Uptime || end.Coredump > start.Coredump {
			fmt.Println("FAIL device rebooted / crashed during stress")
			failed++
		}
	}
	if failed > 0 {
		fmt.Printf("%d phase(s) failed\n", failed)
	}
}
