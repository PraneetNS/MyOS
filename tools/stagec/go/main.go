package main

import (
	"fmt"
	"io"
	"net/http"
	"os"
	"os/exec"
	"sync"
	"time"
)

func testHello() {
	fmt.Println("GO_HELLO_OK")
}

func testConcur() {
	ch := make(chan int, 64)
	var mu sync.Mutex
	sum := 0
	var wg sync.WaitGroup
	for g := 0; g < 4; g++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			for i := 0; i < 10; i++ {
				ch <- id*10 + i
				mu.Lock()
				sum += 1
				mu.Unlock()
			}
		}(g)
	}
	wg.Wait()
	close(ch)
	cnt := 0
	for range ch {
		cnt++
	}
	var maxErrMs float64
	for _, target := range []time.Duration{5 * time.Millisecond, 15 * time.Millisecond, 30 * time.Millisecond} {
		t0 := time.Now()
		time.Sleep(target)
		dt := time.Since(t0)
		errMs := float64((dt - target).Microseconds()) / 1000.0
		if errMs < 0 {
			errMs = -errMs
		}
		if errMs > maxErrMs {
			maxErrMs = errMs
		}
	}
	fmt.Printf("GO_CONCUR_OK cnt=%d sum=%d timer_max_err=%.1fms\n", cnt, sum, maxErrMs)
}

func testFileIO() {
	p := "/tmp/go_io_test.txt"
	if err := os.WriteFile(p, []byte("hello_go_fat16\n"), 0644); err != nil {
		fmt.Printf("GO_FILEIO_ERR write=%v\n", err)
		os.Exit(1)
	}
	b, err := os.ReadFile(p)
	if err != nil || string(b) != "hello_go_fat16\n" {
		fmt.Printf("GO_FILEIO_ERR read=%v data=%q\n", err, string(b))
		os.Exit(1)
	}
	_ = os.Remove(p)
	fmt.Println("GO_FILEIO_OK")
}

func testSelfExe() {
	exe, err := os.Executable()
	if err != nil {
		fmt.Printf("GO_SELFEXE_ERR %v\n", err)
		os.Exit(1)
	}
	fmt.Printf("GO_SELFEXE_OK exe=%s\n", exe)
}

func testExec() {
	out, err := exec.Command("/bin/echo", "GO_EXEC_CHILD").CombinedOutput()
	if err != nil {
		fmt.Printf("GO_EXEC_ERR %v out=%q\n", err, string(out))
		os.Exit(1)
	}
	fmt.Printf("GO_EXEC_OK out=%q\n", string(out))
}

func testHTTP() {
	mux := http.NewServeMux()
	mux.HandleFunc("/ping", func(w http.ResponseWriter, r *http.Request) {
		_, _ = w.Write([]byte("GO_HTTP_PONG"))
	})
	srv := &http.Server{Addr: "127.0.0.1:18080", Handler: mux}
	go func() {
		_ = srv.ListenAndServe()
	}()
	var resp *http.Response
	var err error
	for i := 0; i < 30; i++ {
		resp, err = http.Get("http://127.0.0.1:18080/ping")
		if err == nil {
			break
		}
		time.Sleep(20 * time.Millisecond)
	}
	if err != nil {
		fmt.Printf("GO_HTTP_ERR %v\n", err)
		os.Exit(1)
	}
	defer resp.Body.Close()
	body, _ := io.ReadAll(resp.Body)
	fmt.Printf("GO_HTTP_OK status=%d body=%s\n", resp.StatusCode, string(body))
}

func main() {
	mode := "all"
	if len(os.Args) > 1 {
		mode = os.Args[1]
	}
	switch mode {
	case "hello":
		testHello()
	case "concur":
		testConcur()
	case "fileio":
		testFileIO()
	case "selfexe":
		testSelfExe()
	case "exec":
		testExec()
	case "http":
		testHTTP()
	case "netprobe":
		_, err := http.Get("http://127.0.0.1:18082/ping")
		if err != nil {
			fmt.Printf("GO_NET_ERR %v\n", err)
			os.Exit(1)
		}
		fmt.Println("GO_NET_OK")
	case "timer":
		for _, d := range []time.Duration{
			1 * time.Millisecond, 2 * time.Millisecond, 5 * time.Millisecond,
			10 * time.Millisecond, 15 * time.Millisecond, 25 * time.Millisecond, 50 * time.Millisecond,
		} {
			t0 := time.Now()
			time.Sleep(d)
			el := time.Since(t0)
			fmt.Printf("GO_TIMER target=%v actual=%v err=%.2fms\n", d, el, float64((el-d).Microseconds())/1000.0)
		}
		tk := time.NewTicker(10 * time.Millisecond)
		t0 := time.Now()
		for i := 0; i < 5; i++ {
			<-tk.C
		}
		tk.Stop()
		fmt.Printf("GO_TICKER_5X10MS actual=%v\n", time.Since(t0))
	case "all":
		testHello()
		testConcur()
		testFileIO()
		testSelfExe()
		testExec()
		testHTTP()
		fmt.Println("GO_ALL_TESTS_PASSED")
	default:
		fmt.Printf("unknown mode: %s\n", mode)
		os.Exit(2)
	}
}
