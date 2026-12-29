/** Every offset at which `needle` occurs in `haystack`, overlapping matches included. */
export function findAll(haystack: Uint8Array, needle: Uint8Array): number[] {
  const hits: number[] = []
  const n = needle.length
  if (n === 0 || n > haystack.length) return hits
  const first = needle[0]!
  const last = haystack.length - n
  let pos = haystack.indexOf(first)
  while (pos !== -1 && pos <= last) {
    let i = 1
    while (i < n && haystack[pos + i] === needle[i]) i++
    if (i === n) hits.push(pos)
    pos = haystack.indexOf(first, pos + 1)
  }
  return hits
}
