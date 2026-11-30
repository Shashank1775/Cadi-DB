package lsm

import (
	"encoding/hex"
	"fmt"
	stdfnv "hash/fnv"
	"testing"
)

func TestBloomGoldenHashes(t *testing.T) {
	cases := []struct {
		key  string
		want uint64
	}{
		{"", 0xefd01f60ba992926},
		{"a", 0x82a2a958a9bece5b},
		{"hello", 0xe9c562c0fdb23244},
		{"key0000000000000001", 0xb6006003a8cad199},
	}
	for _, c := range cases {
		if got := bloomHash([]byte(c.key)); got != c.want {
			t.Errorf("bloomHash(%q) = %#x, want %#x", c.key, got, c.want)
		}
	}
}

func TestBloomHashMatchesStdlib(t *testing.T) {
	for _, s := range []string{"", "a", "hello", "key0000000000000001", "\x00\xff binary"} {
		h := stdfnv.New64a()
		_, _ = h.Write([]byte(s))
		if got, want := bloomHash([]byte(s)), fmix64(h.Sum64()); got != want {
			t.Errorf("bloomHash(%q) = %#x, want fmix64(fnv.New64a) = %#x", s, got, want)
		}
		if got, want := fnv1a64([]byte(s)), h.Sum64(); got != want {
			t.Errorf("fnv1a64(%q) = %#x, want %#x", s, got, want)
		}
	}
}

func TestBloomGoldenFilters(t *testing.T) {
	hashesOf := func(keys ...string) []uint64 {
		out := make([]uint64, 0, len(keys))
		for _, k := range keys {
			out = append(out, bloomHash([]byte(k)))
		}
		return out
	}
	k0to9 := make([]string, 10)
	for i := range k0to9 {
		k0to9[i] = fmt.Sprintf("k%d", i)
	}
	cases := []struct {
		name   string
		hashes []uint64
		bits   int
		want   string
	}{
		{"abc/10", hashesOf("a", "b", "c"), 10, "45480d49090d490907"},
		{"k0..k9/10", hashesOf(k0to9...), 10, "d5d4f0f85c46772185685b456e07"},
		{"k0..k9/3", hashesOf(k0to9...), 3, "019778c00840854002"},
	}
	for _, c := range cases {
		if got := hex.EncodeToString(buildBloom(c.hashes, c.bits)); got != c.want {
			t.Errorf("%s: buildBloom = %s, want %s", c.name, got, c.want)
		}
	}
}

func TestBloomK(t *testing.T) {
	cases := map[int]int{10: 7, 1: 1, 100: 30, 0: 1, -5: 1, 3: 2, 32: 22}
	for bits, want := range cases {
		if got := bloomK(bits); got != want {
			t.Errorf("bloomK(%d) = %d, want %d", bits, got, want)
		}
	}
}

func TestBloomNoFalseNegatives(t *testing.T) {
	const n = 10000
	hashes := make([]uint64, n)
	for i := range hashes {
		hashes[i] = bloomHash([]byte(fmt.Sprintf("key%d", i)))
	}
	filter := buildBloom(hashes, 10)
	for i, h := range hashes {
		if !bloomMayContain(filter, h) {
			t.Fatalf("false negative for key%d", i)
		}
	}
}

func TestBloomFalsePositiveRate(t *testing.T) {
	const n = 10000
	hashes := make([]uint64, n)
	for i := range hashes {
		hashes[i] = bloomHash([]byte(fmt.Sprintf("present%d", i)))
	}
	filter := buildBloom(hashes, 10)
	fp := 0
	for i := 0; i < n; i++ {
		if bloomMayContain(filter, bloomHash([]byte(fmt.Sprintf("absent%d", i)))) {
			fp++
		}
	}
	if fp >= n*3/100 {
		t.Fatalf("false positive rate too high: %d/%d", fp, n)
	}
}

func TestBloomMalformedFilterSaysMaybe(t *testing.T) {
	h := bloomHash([]byte("x"))
	if !bloomMayContain(nil, h) || !bloomMayContain([]byte{0}, h) {
		t.Fatal("short filter must answer maybe")
	}
	if !bloomMayContain([]byte{0, 0, 0, 0, 31}, h) || !bloomMayContain([]byte{0, 0, 0, 0, 0}, h) {
		t.Fatal("out-of-range k must answer maybe")
	}
}
