package main

import (
	"bytes"
	"fmt"
	"math"
	"sync/atomic"
	"testing"
	"time"
)

func TestPercentile(t *testing.T) {
	if got := percentile(nil, 50); got != 0 {
		t.Errorf("empty p50 = %v, want 0", got)
	}

	seq := make([]time.Duration, 100)
	for i := range seq {
		seq[i] = time.Duration(i + 1)
	}
	for _, tc := range []struct {
		p    float64
		want time.Duration
	}{{50, 50}, {95, 95}, {99, 99}, {100, 100}} {
		if got := percentile(seq, tc.p); got != tc.want {
			t.Errorf("p%v = %v, want %v", tc.p, got, tc.want)
		}
	}

	one := []time.Duration{42}
	if percentile(one, 50) != 42 || percentile(one, 99) != 42 {
		t.Errorf("single element percentiles != 42")
	}

	ten := make([]time.Duration, 10)
	for i := range ten {
		ten[i] = time.Duration(i + 1)
	}
	if got := percentile(ten, 95); got != 10 {
		t.Errorf("len10 p95 = %v, want 10", got)
	}
	if got := percentile(ten, 50); got != 5 {
		t.Errorf("len10 p50 = %v, want 5", got)
	}
}

func TestSummarize(t *testing.T) {
	lats := []time.Duration{300 * time.Microsecond, 100 * time.Microsecond, 200 * time.Microsecond}
	ph := summarize(10, 2*time.Second, lats, 4)
	if ph.Ops != 10 || ph.Errors != 4 {
		t.Errorf("Ops=%d Errors=%d, want 10 and 4", ph.Ops, ph.Errors)
	}
	if ph.Seconds != 2 {
		t.Errorf("Seconds = %v, want 2", ph.Seconds)
	}
	if ph.OpsPerSec != 5 {
		t.Errorf("OpsPerSec = %v, want 5", ph.OpsPerSec)
	}
	if ph.P50Us != 200 {
		t.Errorf("P50Us = %v, want 200 (input must be sorted)", ph.P50Us)
	}
	if want := micros(300 * time.Microsecond); ph.MaxUs != want {
		t.Errorf("MaxUs = %v, want %v", ph.MaxUs, want)
	}

	zero := summarize(5, 0, []time.Duration{time.Millisecond}, 0)
	if zero.OpsPerSec != 0 || math.IsNaN(zero.OpsPerSec) || math.IsInf(zero.OpsPerSec, 0) {
		t.Errorf("zero wall OpsPerSec = %v, want 0", zero.OpsPerSec)
	}
	if math.IsNaN(zero.Seconds) || math.IsInf(zero.Seconds, 0) {
		t.Errorf("zero wall Seconds not finite: %v", zero.Seconds)
	}
}

func TestRunPhaseVisitsEachIndexOnce(t *testing.T) {
	const total, c = 1000, 7
	counts := make([]int32, total)
	workerOf := make([]int, total)
	ph, err := runPhase(total, c, func(w, i int) error {
		atomic.AddInt32(&counts[i], 1)
		workerOf[i] = w
		return nil
	})
	if err != nil {
		t.Fatalf("unexpected error: %v", err)
	}
	if ph.Ops != total || ph.Errors != 0 {
		t.Errorf("Ops=%d Errors=%d, want %d and 0", ph.Ops, ph.Errors, total)
	}
	for i, n := range counts {
		if n != 1 {
			t.Fatalf("index %d visited %d times", i, n)
		}
		w := workerOf[i]
		lo, hi := w*total/c, (w+1)*total/c
		if i < lo || i >= hi {
			t.Fatalf("index %d assigned to worker %d whose range is [%d,%d)", i, w, lo, hi)
		}
	}
}

func TestRunPhaseErrors(t *testing.T) {
	const total = 1000
	ph, err := runPhase(total, 7, func(w, i int) error {
		if i%10 == 0 {
			return fmt.Errorf("boom %d", i)
		}
		return nil
	})
	if err == nil {
		t.Error("expected a non-nil first error")
	}
	if ph.Errors != 100 {
		t.Errorf("Errors = %d, want 100", ph.Errors)
	}
	if ph.Ops != total {
		t.Errorf("Ops = %d, want %d", ph.Ops, total)
	}
}

func TestRunPhaseSmallAndEmpty(t *testing.T) {
	var n atomic.Int32
	ph, err := runPhase(3, 8, func(w, i int) error {
		n.Add(1)
		return nil
	})
	if err != nil || n.Load() != 3 || ph.Ops != 3 {
		t.Errorf("total=3 c=8: err=%v calls=%d Ops=%d", err, n.Load(), ph.Ops)
	}

	ph, err = runPhase(0, 4, func(w, i int) error {
		t.Errorf("op called for total=0")
		return nil
	})
	if err != nil || ph.Ops != 0 || ph.Errors != 0 {
		t.Errorf("total=0: err=%v Ops=%d Errors=%d", err, ph.Ops, ph.Errors)
	}
}

func TestKeyNames(t *testing.T) {
	if got := keyName(42); got != "key0000000000000042" {
		t.Errorf("keyName(42) = %q", got)
	}
	keys := makeKeys("p/", 3)
	if len(keys) != 3 {
		t.Fatalf("len = %d, want 3", len(keys))
	}
	if got := string(keys[2]); got != "p/key0000000000000002" {
		t.Errorf("makeKeys[2] = %q", got)
	}
}

func TestKVURL(t *testing.T) {
	cases := []struct{ key, want string }{
		{"a/b", "http://h/v1/kv/a%2Fb"},
		{".", "http://h/v1/kv?key=."},
		{"..", "http://h/v1/kv?key=.."},
		{"key0000000000000001", "http://h/v1/kv/key0000000000000001"},
	}
	for _, tc := range cases {
		if got := kvURL("http://h", tc.key); got != tc.want {
			t.Errorf("kvURL(%q) = %q, want %q", tc.key, got, tc.want)
		}
	}
}

func TestValuePool(t *testing.T) {
	p := newValuePool(1, 100)
	if len(p.vals) != valuePoolSize {
		t.Fatalf("pool size = %d, want %d", len(p.vals), valuePoolSize)
	}
	for i, v := range p.vals {
		if len(v) != 100 {
			t.Fatalf("value %d has len %d, want 100", i, len(v))
		}
	}
	q := newValuePool(1, 100)
	for i := range p.vals {
		if !bytes.Equal(p.vals[i], q.vals[i]) {
			t.Fatalf("pools with the same seed differ at %d", i)
		}
	}
	for i := range valuePoolSize {
		if !bytes.Equal(p.get(i), p.get(i+valuePoolSize)) {
			t.Fatalf("get(%d) != get(%d)", i, i+valuePoolSize)
		}
	}
	z := newValuePool(1, 0)
	for i, v := range z.vals {
		if len(v) != 0 {
			t.Fatalf("zero-size value %d has len %d", i, len(v))
		}
	}
}

func TestSectionErrors(t *testing.T) {
	rep := &Report{
		Engine: &EngineSection{Read: Phase{Errors: 2}},
		Bloom:  &BloomSection{Positive: BloomPair{On: BloomRun{Phase: Phase{Errors: 3}}}},
	}
	if got := sectionErrors(rep); got != 5 {
		t.Errorf("sectionErrors = %d, want 5", got)
	}
	if got := sectionErrors(&Report{}); got != 0 {
		t.Errorf("empty report errors = %d, want 0", got)
	}
}
