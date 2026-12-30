package main

import (
	"bytes"
	"context"
	_ "embed"
	"encoding/json"
	"errors"
	"io"
	"os"
	"path/filepath"
	"reflect"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
	"gtrader/manager/internal/runtimequery"
)

//go:embed telemetry.sql
var telemetrySchema string
var observationRun = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9_.-]{0,63}$`)
var errObservation = errors.New("运行观测缺失、冲突或与离线协议不符")

const maxStatusBytes = 64 << 10

func runtimeCounts(from, to map[string]any, keys string) bool {
	for _, key := range strings.Fields(keys) {
		n, ok := from[key].(json.Number)
		if !ok {
			return false
		}
		if _, err := strconv.ParseUint(string(n), 10, 64); err != nil {
			return false
		}
		to[key] = string(n)
	}
	return true
}

// Earlier producers have either no breakdown or only the event counters.
// Never synthesize zero measurements or a recovery for a missing field.
func runtimeAlarms(from, to map[string]any) bool {
	const causes = "backlog stalled writer_failed standby capacity disk protected isolated copy_lost telemetry_dropped"
	rawCounts, hasCounts := from["alarm_events"]
	rawDetails, hasDetails := from["alarm_details"]
	if _, ok := from["alarm_dropped_through"]; ok {
		if !hasDetails || !runtimeCounts(from, to, "alarm_dropped_through") {
			return false
		}
		cut, _ := strconv.ParseUint(to["alarm_dropped_through"].(string), 10, 64)
		dropped, _ := to["dropped"].(string)
		total, err := strconv.ParseUint(dropped, 10, 64)
		if err != nil || cut > total {
			return false
		}
	}
	if !hasCounts {
		return !hasDetails
	}
	counts := map[string]any{}
	events, ok := rawCounts.(map[string]any)
	if !ok || !runtimeCounts(events, counts, causes) || len(events) != len(counts) {
		return false
	}
	to["alarm_events"] = counts
	if !hasDetails {
		return true
	}
	details, ok := rawDetails.(map[string]any)
	if !ok || len(details) != len(counts) {
		return false
	}
	result := map[string]any{}
	for cause, count := range counts {
		v, ok := details[cause].(map[string]any)
		out := map[string]any{}
		if !ok || !runtimeCounts(v, out, "samples duration_ns peak last_recovery_ns") {
			return false
		}
		active, ok := v["active"].(bool)
		// All five numbers were checked as uint64 above.
		n, _ := strconv.ParseUint(count.(string), 10, 64)
		samples, _ := strconv.ParseUint(out["samples"].(string), 10, 64)
		duration, _ := strconv.ParseUint(out["duration_ns"].(string), 10, 64)
		recovery, _ := strconv.ParseUint(out["last_recovery_ns"].(string), 10, 64)
		if !ok || n > samples || recovery > duration || (n == 0) != (out["peak"] == "0") ||
			n == 0 && (active || samples != 0 || duration != 0) || active && n == 1 && recovery != 0 {
			return false
		}
		out["active"] = active
		result[cause] = out
	}
	to["alarm_details"] = result
	return true
}

// Read only the runtime subset of the candidate v2 contract. No account,
// execution or funding information is imported or inferred. Preserve uint64
// telemetry as decimal strings across JSON, PostgreSQL and JavaScript.
func decodeObservation(raw []byte) (map[string]any, error) {
	input := json.NewDecoder(bytes.NewReader(raw))
	input.UseNumber()
	var m map[string]any
	if len(raw) > maxStatusBytes || !uniqueRuntimeFields(json.NewDecoder(bytes.NewReader(raw)), 0) || input.Decode(&m) != nil || input.Decode(new(any)) != io.EOF ||
		m["schema"] != json.Number("2") || m["source"] != "offline" || m["version"] != "11" || m["tenant"] != "1" || m["kind"] != "runtime" {
		return nil, errObservation
	}
	res := map[string]any{"state": m["state"], "day": m["day"]}
	state, _ := m["state"].(string)
	day, _ := m["day"].(string)
	if _, err := time.Parse("20060102", day); err != nil || !strings.HasPrefix(day, "20") || !slices.Contains([]string{"running", "closed", "aborted"}, state) {
		return nil, errObservation
	}
	for _, k := range []string{"generation", "partition", "sequence", "elapsed_ns"} {
		text, _ := m[k].(string)
		n, e := strconv.ParseUint(text, 10, 64)
		if e != nil || n == 0 && k != "elapsed_ns" || strconv.FormatUint(n, 10) != text {
			return nil, errObservation
		}
		res[k] = text
	}
	if !runtimeCounts(m, res, "orders reports corrections fills cancel_requests venue_rejects invalid_times dropped queue_depth queue_capacity queue_peak peak_backlog peak_pending peak_active peak_planned_bytes switches failures warnings timed window") || !runtimeAlarms(m, res) {
		return nil, errObservation
	}
	for _, key := range strings.Fields("a_b_ns b_c_ns a_d_ns a_c_ns monitor refusals") {
		obj, exists := m[key]
		if !exists {
			return nil, errObservation
		}
		if obj == nil && key != "refusals" {
			res[key] = nil
			continue
		}
		v, ok := obj.(map[string]any)
		if !ok {
			return nil, errObservation
		}
		out := map[string]any{}
		switch key {
		case "monitor":
			alarm, _ := v["alarm"].(string)
			term, _ := v["term"].(string)
			id, e := strconv.ParseUint(term, 10, 64)
			if e != nil || id == 0 || strconv.FormatUint(id, 10) != term || !slices.Contains([]string{"healthy", "lagging", "failed", "isolated", "exhausted", "protecting"}, alarm) || !runtimeCounts(v, out, "live_segments active_slots free_slots planned_bytes free_bytes next_bytes free_segments denials draining published_rows confirmed_rows backlog pending_business high_rows resume_rows failed_writers") {
				return nil, errObservation
			}
			out["term"], out["alarm"] = term, alarm
			for _, k := range []string{"protecting", "isolated", "armed", "fits_next"} {
				b, ok := v[k].(bool)
				if !ok {
					return nil, errObservation
				}
				out[k] = b
			}
		case "refusals":
			if !runtimeCounts(v, out, "quote submit dispatch report pressure cancel") {
				return nil, errObservation
			}
		default:
			if !runtimeCounts(v, out, "p50 p99 p999 max") {
				return nil, errObservation
			}
		}
		res[key] = out
	}
	rate, present := m["orders_per_second"]
	if !present {
		return nil, errObservation
	}
	if rate != nil {
		n, ok := rate.(json.Number)
		v, e := n.Float64()
		if !ok || e != nil || v < 0 {
			return nil, errObservation
		}
		res["orders_per_second"] = string(n)
	}
	return res, nil
}

func runtimeSource() (string, string, bool) {
	id, folder := os.Getenv("MANAGER_OBSERVATION_RUN"), os.Getenv("MANAGER_OBSERVATION_DIR")
	return id, folder, observationRun.MatchString(id) && filepath.IsAbs(folder)
}
func readRuntimeFile(dir string) (map[string]any, time.Time, error) {
	var zero time.Time
	entry, err := os.Lstat(dir)
	if err != nil || !entry.IsDir() {
		return nil, zero, errObservation
	}
	path := filepath.Join(dir, "status.json")
	info, err := os.Lstat(path)
	if err != nil || !info.Mode().IsRegular() || info.Size() > maxStatusBytes {
		return nil, zero, errObservation
	}
	f, err := os.Open(path)
	if err != nil {
		return nil, zero, errObservation
	}
	defer f.Close()
	actual, err := f.Stat()
	if err != nil || !os.SameFile(info, actual) {
		return nil, zero, errObservation
	}
	b, err := io.ReadAll(io.LimitReader(f, maxStatusBytes+1))
	if err != nil {
		return nil, zero, errObservation
	}
	parsed, err := decodeObservation(b)
	return parsed, info.ModTime(), err
}

// Serialize the latest observation per explicitly configured run. A stale
// writer cannot overwrite or make an older sample look recently observed.
func sampleRuntime(ctx context.Context, db *pgxpool.Pool) error {
	id, dir, configured := runtimeSource()
	if !configured {
		if dir != "" || id != "" {
			return errObservation
		}
		return nil
	}
	current, when, err := readRuntimeFile(dir)
	if err != nil {
		return err
	}
	seq := current["sequence"].(string)
	encoded, err := json.Marshal(current)
	if err != nil {
		return err
	}
	return pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error {
		if _, err := tx.Exec(ctx, "SELECT pg_advisory_xact_lock(hashtextextended($1,707))", id); err != nil {
			return err
		}
		q := runtimequery.New(tx)
		last, err := q.ReadRuntime(ctx, id)
		if err == nil {
			a, _ := strconv.ParseUint(seq, 10, 64)
			b, _ := strconv.ParseUint(last.Seq, 10, 64)
			var previous map[string]any
			if json.Unmarshal(last.Snapshot, &previous) != nil || a < b || a == b && !reflect.DeepEqual(current, previous) {
				return errObservation
			}
			if a == b {
				return nil
			}
		} else if !errors.Is(err, pgx.ErrNoRows) {
			return err
		}
		count, err := q.RecordRuntime(ctx, runtimequery.RecordRuntimeParams{RunID: id, SequenceNo: seq, GenerationID: current["generation"].(string), DayKey: current["day"].(string), SourceTime: when.UTC().Format(time.RFC3339Nano), Snapshot: encoded})
		if err != nil {
			return err
		}
		if count != 1 {
			return errObservation
		}
		return q.PruneRuntime(ctx, id)
	})
}

func (a accounts) runtimeStatus(c *gin.Context) {
	id, dir, ok := runtimeSource()
	if !ok {
		if id != "" || dir != "" {
			fail(c, 503, errObservation.Error())
			return
		}
		c.JSON(200, gin.H{"configured": false})
		return
	}
	last, err := runtimequery.New(a.db).ReadRuntime(c.Request.Context(), id)
	if errors.Is(err, pgx.ErrNoRows) {
		c.JSON(200, gin.H{"configured": true, "run": id, "stale": true})
		return
	}
	if err != nil {
		internal(c, err)
		return
	}
	current, _, e := readRuntimeFile(dir)
	var saved map[string]any
	if err = json.Unmarshal(last.Snapshot, &saved); err != nil {
		internal(c, err)
		return
	}
	stale := e != nil || time.Since(last.SourceAt.Time) > 30*time.Second || last.SourceAt.Time.After(time.Now().Add(time.Second*2))
	if !stale {
		now, _ := strconv.ParseUint(current["sequence"].(string), 10, 64)
		before, _ := strconv.ParseUint(last.Seq, 10, 64)
		stale = now < before || now == before && !reflect.DeepEqual(current, saved)
	}
	c.JSON(200, gin.H{"configured": true, "run": id, "stale": stale, "data": saved, "at": last.CapturedAt.Time, "sourceAt": last.SourceAt.Time})
}

// Reject duplicate fields at any depth. A producer cannot change the source,
// counter, or alarm by relying on the JSON decoder's last-value behavior.
func uniqueRuntimeFields(input *json.Decoder, depth int) bool {
	if depth > 6 {
		return false
	}
	token, err := input.Token()
	if err != nil {
		return false
	}
	delimiter, container := token.(json.Delim)
	if !container {
		return true
	}
	if delimiter != '{' {
		return false
	}
	keys := make(map[string]bool)
	for input.More() {
		key, err := input.Token()
		name, ok := key.(string)
		if err != nil || !ok || keys[name] {
			return false
		}
		keys[name] = true
		if !uniqueRuntimeFields(input, depth+1) {
			return false
		}
	}
	end, err := input.Token()
	return err == nil && end == json.Delim('}')
}
