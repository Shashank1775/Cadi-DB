// Markdown rendering of the benchmark report.
package main

import (
	"fmt"
	"io"
)

func init() { renderMarkdown = writeMarkdown }

const phaseTableHeader = "| phase | ops | seconds | ops/s | p50 µs | p95 µs | p99 µs | max µs | errors |\n" +
	"|---|---|---|---|---|---|---|---|---|\n"

const bloomTableHeader = "| lookup | bloom | ops/s | p50 µs | p99 µs | block reads/lookup | bloom checks | bloom negatives | false positives | errors |\n" +
	"|---|---|---|---|---|---|---|---|---|---|\n"

// writeMarkdown writes the human-readable report to w. Write errors are ignored.
func writeMarkdown(w io.Writer, rep *Report) {
	c := rep.Config
	fmt.Fprintf(w, "# cadibench %s (n=%d, c=%d, value=%dB, sync=%s, quick=%t, go=%s, %s/%s, cpus=%d)\n\n",
		c.Subcommand, c.N, c.C, c.ValueSize, c.Sync, c.Quick, rep.GoVersion, rep.GOOS, rep.GOARCH, rep.NumCPU)

	if e := rep.Engine; e != nil {
		fmt.Fprint(w, "## engine\n")
		fmt.Fprint(w, phaseTableHeader)
		fmt.Fprintln(w, phaseRow("write", e.Write))
		fmt.Fprintln(w, phaseRow("read", e.Read))
		fmt.Fprintln(w)
	}

	if h := rep.HTTP; h != nil {
		fmt.Fprintf(w, "## http (%s)\n", h.Target)
		fmt.Fprint(w, phaseTableHeader)
		fmt.Fprintln(w, phaseRow("write", h.Write))
		fmt.Fprintln(w, phaseRow("read", h.Read))
		fmt.Fprintln(w)
	}

	if b := rep.Bloom; b != nil {
		fmt.Fprintf(w, "## bloom (keys=%d, tables=%d, lookups=%d)\n", b.Keys, b.Tables, b.Lookups)
		fmt.Fprint(w, bloomTableHeader)
		fmt.Fprintln(w, bloomRow("negative", "off", b.Negative.Off))
		fmt.Fprintln(w, bloomRow("negative", "on", b.Negative.On))
		fmt.Fprintln(w, bloomRow("positive", "off", b.Positive.Off))
		fmt.Fprintln(w, bloomRow("positive", "on", b.Positive.On))
		fmt.Fprintln(w)
		fmt.Fprint(w, "| lookup | speedup (on vs off) |\n|---|---|\n")
		fmt.Fprintf(w, "| negative | %.2fx |\n", b.Negative.Speedup)
		fmt.Fprintf(w, "| positive | %.2fx |\n", b.Positive.Speedup)
		fmt.Fprintln(w)
	}
}

// phaseRow formats one row of an engine or http phase table (no trailing newline).
func phaseRow(name string, p Phase) string {
	return fmt.Sprintf("| %s | %d | %.3f | %.0f | %.1f | %.1f | %.1f | %.1f | %d |",
		name, p.Ops, p.Seconds, p.OpsPerSec, p.P50Us, p.P95Us, p.P99Us, p.MaxUs, p.Errors)
}

// bloomRow formats one row of the bloom table (no trailing newline).
func bloomRow(kind, mode string, r BloomRun) string {
	return fmt.Sprintf("| %s | %s | %.0f | %.1f | %.1f | %.3f | %d | %d | %d | %d |",
		kind, mode, r.OpsPerSec, r.P50Us, r.P99Us, r.BlockReadsPerLookup,
		r.BloomChecks, r.BloomNegatives, r.FalsePositives, r.Errors)
}
