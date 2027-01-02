package main

import (
	"context"
	"crypto/rand"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

// Versioned allowlist. Deliberately no credentials, login sessions, grants,
// generated files or runnable configuration. This is a business archive.
const oldArchiveTables = `accounts account_groups account_templates account_events account_funds account_counters account_terminals account_traders
audit book_modes daily_closings daily_owners daily_terms fund_balances fund_ledger fund_requests history
mandates mandate_templates market_intents market_runs market_versions monitor_alerts monitor_samples
ops_calendar ops_category ops_contract ops_currency ops_exchange ops_fx ops_lifecycle ops_mapping ops_option ops_parameter ops_price ops_product ops_region ops_rule ops_session
policy_versions portfolio portfolio_funds rate_batches rate_rules reconcile reconcile_events release_requests release_statements
revision_entries revision_epochs revision_intents revision_jobs revision_plans revision_receipts risk_cases risk_marks
roll_calendar roll_openings roll_parameters roll_plans roll_state runtime_samples settlement_heads settlement_reviews settlement_trials
trade_adjustments trade_counter_facts trade_cuts trade_fill_facts trade_frames trade_order_facts v2_checks v2_events v2_proofs v2_windows`

const v6ArchiveTables = oldArchiveTables + " ops_productsession ops_productspec ops_priceinput price_reviews market_rules desk_risk_targets desk_risk_checks"

const archiveTables = v6ArchiveTables + " trade_links counter_statements close_routes close_checks"

type archiveFile struct {
	Columns       []string `json:",omitempty"`
	Table, SHA256 string
	Rows          int64
}
type archiveManifest struct {
	Format  string
	Created time.Time
	Files   []archiveFile
}

const archiveFormat = "manager-business-v7-copy1"
const v6ArchiveFormat = "manager-business-v6-copy1"
const previousArchiveFormat = "manager-business-v5-copy1"
const legacyArchiveFormat = "manager-business-v4-copy1"

var errArchive = errors.New("incomplete or inconsistent manager archive")

func checksum(data []byte) string {
	sum := sha256.Sum256(data)
	return hex.EncodeToString(sum[:])
}

// Binary COPY is positional. In particular market_rules.setting is appended
// on upgraded installations but precedes day on new installations.
func archiveColumns(ctx context.Context, tx pgx.Tx, name string) ([]string, error) {
	var cols []string
	err := tx.QueryRow(ctx, `SELECT array_agg(attname::text ORDER BY attnum) FROM pg_attribute
 WHERE attrelid=$1::text::regclass AND attnum>0 AND NOT attisdropped`, "manager_"+name).Scan(&cols)
	if err == nil && len(cols) == 0 {
		return nil, errArchive
	}
	return cols, err
}

func restoreProjection(info archiveFile, format string, local []string, input *os.File) (string, error) {
	if format == archiveFormat || format == v6ArchiveFormat {
		expected, got := slices.Clone(local), slices.Clone(info.Columns)
		slices.Sort(expected)
		slices.Sort(got)
		if !slices.Equal(expected, got) {
			return "", errArchive
		}
		local = info.Columns
	} else {
		if len(info.Columns) > 0 {
			return "", errArchive
		}
		// Pre-v6 writers never emitted COPY extensions. Only known appended
		// fields can be omitted. An empty archive table has no row width.
		trailing := map[string]string{"accounts": "allocation_versions", "ops_contract": "lasttrade", "risk_cases": "restore_id"}[info.Table]
		if format == legacyArchiveFormat && info.Table == "v2_checks" {
			trailing = "summary"
		}
		if trailing != "" {
			var header [21]byte
			if _, err := input.ReadAt(header[:], 0); err != nil || binary.BigEndian.Uint32(header[15:19]) != 0 {
				return "", errArchive
			}
			width := int(binary.BigEndian.Uint16(header[19:]))
			if width == 65535 || width == len(local)-1 {
				if len(local) < 2 || local[len(local)-1] != trailing {
					return "", errArchive
				}
				local = local[:len(local)-1]
			} else if width != len(local) || info.Table == "v2_checks" {
				return "", errArchive
			}
		}
	}
	quoted := make([]string, len(local))
	for i, col := range local {
		quoted[i] = pgx.Identifier{col}.Sanitize()
	}
	return strings.Join(quoted, ","), nil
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
			cols, e := archiveColumns(ctx, tx, name)
			if e != nil {
				return e
			}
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
			manifest.Files = append(manifest.Files, archiveFile{Table: name, Columns: cols, SHA256: hex.EncodeToString(h.Sum(nil)), Rows: tag.RowsAffected()})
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
	if checksum(raw) != digest || json.Unmarshal(raw, &m) != nil {
		return "", errArchive
	}
	names := strings.Fields(archiveTables)
	if m.Format == legacyArchiveFormat || m.Format == previousArchiveFormat {
		names = strings.Fields(oldArchiveTables)
	} else if m.Format == v6ArchiveFormat {
		names = strings.Fields(v6ArchiveTables)
	} else if m.Format != archiveFormat {
		return "", errArchive
	}
	if len(m.Files) != len(names) {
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
			local, e := archiveColumns(ctx, tx, name)
			if e != nil {
				return e
			}
			input, e := root.Open(name + ".copy")
			if e != nil {
				return e
			}
			columns, e := restoreProjection(info, m.Format, local, input)
			if e == nil {
				_, e = tx.Exec(ctx, "CREATE TABLE "+target+" AS SELECT "+columns+" FROM "+source+" WITH NO DATA")
			}
			if e != nil {
				return errors.Join(e, input.Close())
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
