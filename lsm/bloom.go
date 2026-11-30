package lsm

import "math"

// fnv1a64 returns the 64-bit FNV-1a hash of b (identical to hash/fnv New64a).
func fnv1a64(b []byte) uint64 {
	h := uint64(14695981039346656037)
	for _, c := range b {
		h ^= uint64(c)
		h *= 1099511628211
	}
	return h
}

// fmix64 is the MurmurHash3 64-bit finalizer (see docs/FORMAT.md).
func fmix64(x uint64) uint64 {
	x ^= x >> 33
	x *= 0xff51afd7ed558ccd
	x ^= x >> 33
	x *= 0xc4ceb9fe1a85ec53
	x ^= x >> 33
	return x
}

// bloomHash is the filter hash of a key: fmix64(fnv1a64(key)).
func bloomHash(key []byte) uint64 { return fmix64(fnv1a64(key)) }

// bloomK returns the number of probes for a given bits-per-key: round(bitsPerKey*0.69) in [1,30].
func bloomK(bitsPerKey int) int {
	k := int(math.Round(float64(bitsPerKey) * 0.69))
	return min(max(k, 1), 30)
}

// buildBloom builds a bloom block (bitArray | k:u8, see docs/FORMAT.md) without the trailing CRC.
func buildBloom(hashes []uint64, bitsPerKey int) []byte {
	nbits := max(64, len(hashes)*bitsPerKey)
	nbits = (nbits + 7) / 8 * 8
	nbytes := nbits / 8
	arr := make([]byte, nbytes+1)
	k := bloomK(bitsPerKey)
	for _, h := range hashes {
		h1 := uint32(h)
		h2 := uint32(h >> 32)
		for i := uint32(0); i < uint32(k); i++ {
			bit := (h1 + i*h2) % uint32(nbits)
			arr[bit/8] |= 1 << (bit % 8)
		}
	}
	arr[nbytes] = byte(k)
	return arr
}

// bloomMayContain reports whether the key with hash h may be present. Malformed filters
// (too short or an out-of-range k byte) answer "maybe" so that correctness never depends on them.
func bloomMayContain(filter []byte, h uint64) bool {
	if len(filter) < 2 {
		return true
	}
	k := int(filter[len(filter)-1])
	if k < 1 || k > 30 {
		return true
	}
	nbits := uint32((len(filter) - 1) * 8)
	h1 := uint32(h)
	h2 := uint32(h >> 32)
	for i := uint32(0); i < uint32(k); i++ {
		bit := (h1 + i*h2) % nbits
		if filter[bit/8]&(1<<(bit%8)) == 0 {
			return false
		}
	}
	return true
}
