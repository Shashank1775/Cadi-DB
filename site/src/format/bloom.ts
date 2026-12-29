// The Bloom filter probe from docs/FORMAT.md section 4.

const FNV_OFFSET = 14695981039346656037n
const FNV_PRIME = 1099511628211n
const MASK64 = (1n << 64n) - 1n

function fnv1a64(key: Uint8Array): bigint {
  let h = FNV_OFFSET
  for (const b of key) h = ((h ^ BigInt(b)) * FNV_PRIME) & MASK64
  return h
}

function fmix64(x: bigint): bigint {
  x ^= x >> 33n
  x = (x * 0xff51afd7ed558ccdn) & MASK64
  x ^= x >> 33n
  x = (x * 0xc4ceb9fe1a85ec53n) & MASK64
  x ^= x >> 33n
  return x
}

/**
 * Tests `key` against a Bloom block (`bitArray | k`, without its CRC). False means the key is
 * certainly not in the table. A block too small to hold a filter cannot rule anything out.
 */
export function bloomMayContain(bloomBlock: Uint8Array, key: Uint8Array): boolean {
  const nbytes = bloomBlock.length - 1
  const k = bloomBlock[nbytes] ?? 0
  if (nbytes < 1 || k === 0) return true
  const nbits = nbytes * 8
  const h = fmix64(fnv1a64(key))
  const h1 = Number(h & 0xffffffffn)
  const h2 = Number(h >> 32n)
  for (let i = 0; i < k; i++) {
    // uint32 wrap-around, as in the engine.
    const bit = ((h1 + i * h2) % 4294967296) % nbits
    if (!(bloomBlock[bit >> 3]! & (1 << (bit & 7)))) return false
  }
  return true
}
