package main

import (
	"crypto/rand"
	"crypto/sha256"
	"database/sql"
	"encoding/base64"
	"errors"
	"time"

	_ "modernc.org/sqlite"
)

type keyInfo struct {
	ID        int64  `json:"id"`
	Name      string `json:"name"`
	Prefix    string `json:"prefix"`
	CreatedAt string `json:"createdAt"`
	LastUsed  string `json:"lastUsed"`
	Revoked   bool   `json:"revoked"`
}

type usage struct {
	Session   string `json:"session"`
	KeyID     int64  `json:"keyId"`
	Host      string `json:"host"`
	StartedAt string `json:"startedAt"`
	EndedAt   string `json:"endedAt"`
	ToHost    int64  `json:"toHost"`
	ToViewer  int64  `json:"toViewer"`
	Reason    string `json:"reason"`
}

type store struct {
	db *sql.DB
}

func openStore(path string) (*store, error) {
	db, err := sql.Open("sqlite", path)
	if err != nil {
		return nil, err
	}
	db.SetMaxOpenConns(1)
	_, err = db.Exec(`
		PRAGMA journal_mode = WAL;
		CREATE TABLE IF NOT EXISTS api_keys (
			id INTEGER PRIMARY KEY, name TEXT NOT NULL, prefix TEXT NOT NULL,
			hash BLOB NOT NULL UNIQUE, created_at TEXT NOT NULL, last_used TEXT NOT NULL DEFAULT '',
			revoked INTEGER NOT NULL DEFAULT 0
		);
		CREATE TABLE IF NOT EXISTS usage (
			session TEXT PRIMARY KEY, key_id INTEGER NOT NULL, host TEXT NOT NULL,
			started_at TEXT NOT NULL, ended_at TEXT NOT NULL, to_host INTEGER NOT NULL,
			to_viewer INTEGER NOT NULL, reason TEXT NOT NULL
		);
		CREATE INDEX IF NOT EXISTS usage_key_time ON usage(key_id, started_at);
		CREATE TABLE IF NOT EXISTS relay_settings (
			name TEXT PRIMARY KEY, value TEXT NOT NULL
		);
		INSERT OR IGNORE INTO relay_settings(name, value) VALUES ('transport', 'tcp');
	`)
	if err != nil {
		db.Close()
		return nil, err
	}
	return &store{db: db}, nil
}

func (s *store) transport() (transportMode, error) {
	var mode transportMode
	err := s.db.QueryRow(`SELECT value FROM relay_settings WHERE name = 'transport'`).Scan(&mode)
	return mode, err
}

func (s *store) setTransport(mode transportMode) error {
	_, err := s.db.Exec(`UPDATE relay_settings SET value = ? WHERE name = 'transport'`, mode)
	return err
}

func randomToken(size int) (string, error) {
	data := make([]byte, size)
	if _, err := rand.Read(data); err != nil {
		return "", err
	}
	return base64.RawURLEncoding.EncodeToString(data), nil
}

func timestamp() string {
	return time.Now().UTC().Format(time.RFC3339)
}

func (s *store) newKey(name string) (keyInfo, string, error) {
	token, err := randomToken(32)
	if err != nil {
		return keyInfo{}, "", err
	}
	token = "rd_" + token
	digest := sha256.Sum256([]byte(token))
	key := keyInfo{Name: name, Prefix: token[:11], CreatedAt: timestamp()}
	result, err := s.db.Exec("INSERT INTO api_keys(name,prefix,hash,created_at) VALUES(?,?,?,?)",
		key.Name, key.Prefix, digest[:], key.CreatedAt)
	if err != nil {
		return keyInfo{}, "", err
	}
	key.ID, err = result.LastInsertId()
	return key, token, err
}

func (s *store) authenticate(token string) (int64, error) {
	digest := sha256.Sum256([]byte(token))
	var id int64
	err := s.db.QueryRow(
		"UPDATE api_keys SET last_used = ? WHERE hash = ? AND revoked = 0 RETURNING id",
		timestamp(), digest[:]).Scan(&id)
	return id, err
}

func (s *store) keys() ([]keyInfo, error) {
	rows, err := s.db.Query("SELECT id,name,prefix,created_at,last_used,revoked FROM api_keys ORDER BY id DESC")
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	keys := []keyInfo{}
	for rows.Next() {
		var key keyInfo
		if err := rows.Scan(&key.ID, &key.Name, &key.Prefix, &key.CreatedAt, &key.LastUsed, &key.Revoked); err != nil {
			return nil, err
		}
		keys = append(keys, key)
	}
	return keys, rows.Err()
}

func (s *store) revoke(id int64) error {
	result, err := s.db.Exec("UPDATE api_keys SET revoked = 1 WHERE id = ?", id)
	if err != nil {
		return err
	}
	count, err := result.RowsAffected()
	if err != nil {
		return err
	}
	if count == 0 {
		return sql.ErrNoRows
	}
	return nil
}

func (s *store) record(entry usage) error {
	_, err := s.db.Exec(`INSERT INTO usage(session,key_id,host,started_at,ended_at,to_host,to_viewer,reason)
		VALUES(?,?,?,?,?,?,?,?)`, entry.Session, entry.KeyID, entry.Host, entry.StartedAt, entry.EndedAt,
		entry.ToHost, entry.ToViewer, entry.Reason)
	return err
}

func (s *store) history(keyID int64, from, through string) ([]usage, error) {
	rows, err := s.db.Query(`SELECT session,key_id,host,started_at,ended_at,to_host,to_viewer,reason
		FROM usage WHERE (? = 0 OR key_id = ?) AND (? = '' OR started_at >= ?)
		AND (? = '' OR started_at < ?) ORDER BY started_at DESC LIMIT 200`,
		keyID, keyID, from, from, through, through)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	entries := []usage{}
	for rows.Next() {
		var entry usage
		if err := rows.Scan(&entry.Session, &entry.KeyID, &entry.Host, &entry.StartedAt, &entry.EndedAt,
			&entry.ToHost, &entry.ToViewer, &entry.Reason); err != nil {
			return nil, err
		}
		entries = append(entries, entry)
	}
	return entries, rows.Err()
}

func databaseError(err error) bool {
	return err != nil && !errors.Is(err, sql.ErrNoRows)
}
