package main

import (
	"context"
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

// Versioned allowlist. Deliberately no credentials, login sessions, grants,
// generated files or runnable configuration. This is a business archive.
const archiveTables = `accounts account_groups account_templates account_events account_funds account_counters account_terminals account_traders
audit book_modes daily_closings daily_owners daily_terms fund_balances fund_ledger fund_requests history
mandates mandate_templates market_intents market_runs market_versions monitor_alerts monitor_samples
ops_calendar ops_category ops_contract ops_currency ops_exchange ops_fx ops_lifecycle ops_mapping ops_option ops_parameter ops_price ops_product ops_region ops_rule ops_session
policy_versions portfolio portfolio_funds rate_batches rate_rules reconcile reconcile_events release_requests release_statements
revision_entries revision_epochs revision_intents revision_jobs revision_plans revision_receipts risk_cases risk_marks
roll_calendar roll_openings roll_parameters roll_plans roll_state runtime_samples settlement_heads settlement_reviews settlement_trials
trade_adjustments trade_counter_facts trade_cuts trade_fill_facts trade_frames trade_order_facts v2_checks v2_events v2_proofs v2_windows`

type archiveFile struct {
	Table, SHA256 string
	Rows          int64
}
type archiveManifest struct {
	Format  string
	Created time.Time
	Files   []archiveFile
}

const archiveFormat = "manager-business-v5-copy1"
const legacyArchiveFormat = "manager-business-v4-copy1"

var errArchive = errors.New("incomplete or inconsistent manager archive")

func checksum(data []byte) string {
	sum := sha256.Sum256(data)
	return hex.EncodeToString(sum[:])
}
func writeArchive(ctx context.Context, db *pgxpool.Pool, dir string) (string, error) {
	if !filepath.IsAbs(dir) {
		return "", errArchive
	}
	if err := os.Mkdir(dir, 0700); err != nil {
		return "", err
	}
	root, err := os.OpenRoot(dir)
	if err != nil {
		return "", err
	}
	defer root.Close()
	manifest := archiveManifest{Format: archiveFormat}
	err = pgx.BeginTxFunc(ctx, db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		if e := tx.QueryRow(ctx, "SELECT transaction_timestamp()").Scan(&manifest.Created); e != nil {
			return e
		}
		for _, name := range strings.Fields(archiveTables) {
			f, e := root.OpenFile(name+".copy", os.O_CREATE|os.O_EXCL|os.O_WRONLY, 0600)
			if e != nil {
				return e
			}
			h := sha256.New()
			table := pgx.Identifier{"manager_" + name}.Sanitize()
			tag, e := tx.Conn().PgConn().CopyTo(ctx, io.MultiWriter(f, h), "COPY (SELECT * FROM "+table+" ORDER BY ctid) TO STDOUT (FORMAT binary)")
			if e == nil {
				e = f.Sync()
			}
			if e = errors.Join(e, f.Close()); e != nil {
				return e
			}
			manifest.Files = append(manifest.Files, archiveFile{name, hex.EncodeToString(h.Sum(nil)), tag.RowsAffected()})
		}
		return nil
	})
	if err != nil {
		return "", err
	}
	raw, err := json.Marshal(manifest)
	if err != nil {
		return "", err
	}
	f, err := root.OpenFile("manifest.json", os.O_CREATE|os.O_EXCL|os.O_WRONLY, 0600)
	if err != nil {
		return "", err
	}
	_, err = f.Write(raw)
	if err = errors.Join(err, f.Sync(), f.Close()); err != nil {
		return "", err
	}
	d, err := root.Open(".")
	if err != nil {
		return "", err
	}
	if err = errors.Join(d.Sync(), d.Close()); err != nil {
		return "", err
	}
	return checksum(raw), nil
}

// Only restore into a NEW, non-runnable namespace. Read no DDL or relation
// names from the archive. Never unlock an uncertain delivery on recovery.
func rehearseArchive(ctx context.Context, db *pgxpool.Pool, dir, digest string) (string, error) {
	if !filepath.IsAbs(dir) || len(digest) != 64 {
		return "", errArchive
	}
	root, err := os.OpenRoot(dir)
	if err != nil {
		return "", err
	}
	defer root.Close()
	file, err := root.Open("manifest.json")
	if err != nil {
		return "", err
	}
	raw, err := io.ReadAll(io.LimitReader(file, 1<<20))
	if err = errors.Join(err, file.Close()); err != nil {
		return "", err
	}
	var m archiveManifest
	names := strings.Fields(archiveTables)
	if checksum(raw) != digest || json.Unmarshal(raw, &m) != nil || (m.Format != archiveFormat && m.Format != legacyArchiveFormat) || len(m.Files) != len(names) {
		return "", errArchive
	}
	schema := "drill_" + strings.ToLower(rand.Text())
	err = pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error {
		ns := pgx.Identifier{schema}.Sanitize()
		if _, e := tx.Exec(ctx, "CREATE SCHEMA "+ns+"; REVOKE ALL ON SCHEMA "+ns+" FROM PUBLIC; CREATE TABLE "+ns+".manager_installation AS SELECT true singleton,'archive'::text profile,0::integer version"); e != nil {
			return e
		}
		for i, name := range names {
			info := m.Files[i]
			if info.Table != name || info.Rows < 0 {
				return errArchive
			}
			target := pgx.Identifier{schema, "manager_" + name}.Sanitize()
			source := pgx.Identifier{"manager_" + name}.Sanitize()
			columns := "*"
			// Binary COPY is positional. Reconstruct the v4 shape before
			// checking its digest, leaving the restored archive read-only.
			if name == "v2_checks" && m.Format == legacyArchiveFormat {
				columns = "run,observed,segments,confirmed,frozen,captured_at"
			}
			if _, e := tx.Exec(ctx, "CREATE TABLE "+target+" AS SELECT "+columns+" FROM "+source+" WITH NO DATA"); e != nil {
				return e
			}
			input, e := root.Open(name + ".copy")
			if e != nil {
				return e
			}
			h := sha256.New()
			tag, e := tx.Conn().PgConn().CopyFrom(ctx, io.TeeReader(input, h), "COPY "+target+" FROM STDIN (FORMAT binary)")
			if e = errors.Join(e, input.Close()); e != nil {
				return e
			}
			if tag.RowsAffected() != info.Rows || hex.EncodeToString(h.Sum(nil)) != info.SHA256 {
				return errArchive
			}
			// Re-read the reconstructed rows, not just the input stream.
			h.Reset()
			check, e := tx.Conn().PgConn().CopyTo(ctx, h, "COPY (SELECT * FROM "+target+" ORDER BY ctid) TO STDOUT (FORMAT binary)")
			if e != nil {
				return e
			}
			if check.RowsAffected() != info.Rows || hex.EncodeToString(h.Sum(nil)) != info.SHA256 {
				return errArchive
			}
			if _, e = tx.Exec(ctx, "CREATE TRIGGER archive_readonly BEFORE INSERT OR UPDATE OR DELETE OR TRUNCATE ON "+target+" FOR EACH STATEMENT EXECUTE FUNCTION manager_preserve_ledger()"); e != nil {
				return e
			}
		}
		return nil
	})
	if err != nil {
		return "", err
	}
	return schema, nil
}

func archiveMode(ctx context.Context, db *pgxpool.Pool, mode string) error {
	dir := os.Getenv("MANAGER_ARCHIVE_DIR")
	if mode == "snapshot" {
		hash, err := writeArchive(ctx, db, dir)
		if err == nil {
			fmt.Println("manifest_sha256", hash)
		}
		return err
	}
	schema, err := rehearseArchive(ctx, db, dir, os.Getenv("MANAGER_ARCHIVE_SHA256"))
	if err != nil {
		return err
	}
	var closings, versions, unresolved, missing int64
	ns := pgx.Identifier{schema}.Sanitize() + ".manager_"
	err = db.QueryRow(ctx, strings.ReplaceAll(`SELECT
 (SELECT count(*) FROM @daily_closings),(SELECT count(*) FROM @revision_entries),
 (SELECT count(*) FROM @market_intents WHERE response IS NULL),
 (SELECT count(*) FROM @revision_intents i LEFT JOIN @revision_receipts r USING(job,nonce) WHERE r.job IS NULL)`, "@", ns)).Scan(&closings, &versions, &unresolved, &missing)
	if err == nil {
		fmt.Printf("read_only_schema=%s closings=%d corrections=%d unresolved_clock=%d unresolved_revision=%d\n", schema, closings, versions, unresolved, missing)
	}
	return err
}
