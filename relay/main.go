package main

import (
	"context"
	"crypto/tls"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"log"
	"net"
	"net/http"
	"os"
	"os/signal"
	"path/filepath"
	"syscall"
	"time"

	kcp "github.com/xtaci/kcp-go/v5"
)

type settings struct {
	RelayListen      string `json:"relayListen"`
	AdminListen      string `json:"adminListen"`
	TLSCert          string `json:"tlsCert"`
	TLSKey           string `json:"tlsKey"`
	Database         string `json:"database"`
	AdminUser        string `json:"adminUser"`
	AdminPasswordEnv string `json:"adminPasswordEnv"`
}

func readSettings(path string) (settings, error) {
	file, err := os.Open(path)
	if err != nil {
		return settings{}, err
	}
	defer file.Close()
	cfg := settings{RelayListen: ":8443", AdminListen: "127.0.0.1:8444", Database: "relay.sqlite",
		AdminUser: "admin", AdminPasswordEnv: "REMOTE_DESK_ADMIN_PASSWORD"}
	decoder := json.NewDecoder(file)
	decoder.DisallowUnknownFields()
	if err := decoder.Decode(&cfg); err != nil {
		return settings{}, err
	}
	for _, field := range []*string{&cfg.TLSCert, &cfg.TLSKey, &cfg.Database} {
		if *field == "" {
			return settings{}, errors.New("tlsCert, tlsKey and database must be set")
		}
		if !filepath.IsAbs(*field) {
			*field = filepath.Join(filepath.Dir(path), *field)
		}
	}
	if cfg.RelayListen == "" || cfg.AdminListen == "" || cfg.AdminUser == "" || cfg.AdminPasswordEnv == "" {
		return settings{}, errors.New("listener addresses and admin account must be set")
	}
	return cfg, nil
}

func serve(cfg settings) error {
	password := os.Getenv(cfg.AdminPasswordEnv)
	if len(password) < 12 {
		return fmt.Errorf("set %s to an admin password of at least 12 bytes", cfg.AdminPasswordEnv)
	}
	certificate, err := tls.LoadX509KeyPair(cfg.TLSCert, cfg.TLSKey)
	if err != nil {
		return err
	}
	tlsConfig := &tls.Config{Certificates: []tls.Certificate{certificate}, MinVersion: tls.VersionTLS12,
		CipherSuites: []uint16{
			tls.TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256, tls.TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
			tls.TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256, tls.TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
			tls.TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA, // Windows 7 Schannel with an RSA certificate.
		}}
	db, err := openStore(cfg.Database)
	if err != nil {
		return err
	}
	defer db.db.Close()
	gateway := newRelay(db)

	relayListener, err := tls.Listen("tcp", cfg.RelayListen, tlsConfig)
	if err != nil {
		return err
	}
	defer relayListener.Close()
	udp, err := kcp.ListenWithOptions(relayListener.Addr().String(), nil, 0, 0)
	if err != nil {
		return fmt.Errorf("listen for KCP: %w", err)
	}
	defer udp.Close()
	kcpListener := tls.NewListener(kcpRelayListener{udp}, tlsConfig)
	adminTCP, err := net.Listen("tcp", cfg.AdminListen)
	if err != nil {
		return err
	}
	defer adminTCP.Close()
	admin := &http.Server{Handler: newAdmin(gateway, cfg.AdminUser, password),
		ReadHeaderTimeout: 5 * time.Second, ReadTimeout: 15 * time.Second, WriteTimeout: 15 * time.Second,
		IdleTimeout: 60 * time.Second}
	ctx, cancel := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer cancel()
	result := make(chan error, 3)
	go func() { result <- gateway.serve(relayListener) }()
	go func() { result <- gateway.serveTransport(kcpListener, true) }()
	go func() { result <- admin.Serve(tls.NewListener(adminTCP, tlsConfig)) }()
	log.Printf("relay TCP %s, KCP/UDP %s, admin https://%s", relayListener.Addr(), udp.Addr(), adminTCP.Addr())
	select {
	case err := <-result:
		return err
	case <-ctx.Done():
		shutdown, release := context.WithTimeout(context.Background(), 5*time.Second)
		defer release()
		return admin.Shutdown(shutdown)
	}
}

func run(args []string) error {
	if len(args) == 0 || args[0] != "serve" {
		return errors.New("usage: relay serve --config ./relay.json")
	}
	flags := flag.NewFlagSet("serve", flag.ContinueOnError)
	path := flags.String("config", "relay.json", "configuration file")
	if err := flags.Parse(args[1:]); err != nil {
		return err
	}
	if flags.NArg() != 0 {
		return errors.New("unexpected arguments")
	}
	cfg, err := readSettings(*path)
	if err != nil {
		return err
	}
	return serve(cfg)
}

func main() {
	if err := run(os.Args[1:]); err != nil && err != flag.ErrHelp {
		log.Fatal(err)
	}
}
