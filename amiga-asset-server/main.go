package main

import (
	"fmt"
	"log"
	"net"
	"net/http"
	"os"
	"path"
	"path/filepath"
	"strings"
	"time"
)

const adfSize = 901120

func main() {
	root := os.Getenv("AMIGA_ASSET_ROOT")
	if root == "" {
		root = "./media"
	}
	listen := os.Getenv("AMIGA_ASSET_LISTEN")
	if listen == "" {
		listen = ":8082"
	}
	root, err := filepath.Abs(root)
	if err != nil {
		log.Fatal(err)
	}
	root, err = filepath.EvalSymlinks(root)
	if err != nil {
		log.Fatal(err)
	}
	mux := http.NewServeMux()
	mux.HandleFunc("/disk/", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodGet && r.Method != http.MethodHead {
			http.Error(w, "method not allowed", http.StatusMethodNotAllowed)
			return
		}
		if !privatePeer(r.RemoteAddr) {
			http.Error(w, "private network clients only", http.StatusForbidden)
			return
		}
		name := strings.TrimPrefix(r.URL.Path, "/disk/")
		clean := path.Clean("/" + name)
		if clean == "/" || clean != "/"+name || !strings.EqualFold(filepath.Ext(clean), ".adf") {
			http.NotFound(w, r)
			return
		}
		filePath := filepath.Join(root, filepath.FromSlash(strings.TrimPrefix(clean, "/")))
		if !strings.HasPrefix(filePath, root+string(os.PathSeparator)) {
			http.NotFound(w, r)
			return
		}
		filePath, err = filepath.EvalSymlinks(filePath)
		if err != nil || !strings.HasPrefix(filePath, root+string(os.PathSeparator)) {
			http.NotFound(w, r)
			return
		}
		file, err := os.Open(filePath)
		if err != nil {
			http.NotFound(w, r)
			return
		}
		defer file.Close()
		info, err := file.Stat()
		if err != nil || !info.Mode().IsRegular() || info.Size() != adfSize {
			http.Error(w, "only standard 901120-byte DD ADF files are served", http.StatusUnsupportedMediaType)
			return
		}
		w.Header().Set("Content-Type", "application/octet-stream")
		w.Header().Set("X-Content-Type-Options", "nosniff")
		http.ServeContent(w, r, filepath.Base(filePath), info.ModTime(), file)
	})
	mux.HandleFunc("/", func(w http.ResponseWriter, r *http.Request) {
		http.NotFound(w, r)
	})
	server := &http.Server{
		Addr:              listen,
		Handler:           mux,
		ReadHeaderTimeout: 5 * time.Second,
		ReadTimeout:       10 * time.Second,
		WriteTimeout:      90 * time.Second,
		IdleTimeout:       30 * time.Second,
	}
	if err := http.ListenAndServe(listen, server.Handler); err != nil {
		log.Fatal(fmt.Errorf("amiga asset server: %w", err))
	}
}

func privatePeer(remote string) bool {
	host, _, err := net.SplitHostPort(remote)
	if err != nil {
		return false
	}
	ip := net.ParseIP(host)
	return ip != nil && (ip.IsPrivate() || ip.IsLoopback())
}
