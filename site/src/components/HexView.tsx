import { useMemo } from 'react'
import { buildRows, type Run } from '../state/hex'
import type { Region } from '../format'

interface Props {
  bytes: Uint8Array
  regions: Region[]
  hits: number[]
  needleLength: number
  from: number
  to: number
  perRow: number
  label: string
}

function Runs({ runs, spaced }: { runs: Run[]; spaced?: boolean }) {
  return runs.flatMap((run, i) => [
    i > 0 && spaced ? ' ' : null,
    <span key={i} className={`b b-${run.cls}`} title={run.title}>
      {run.text}
    </span>,
  ])
}

/** Hex and text columns for one slice of a file. Bytes are drawn as text, never as markup. */
export function HexView(p: Props) {
  const rows = useMemo(
    () => buildRows(p.bytes, p.regions, p.hits, p.needleLength, p.from, p.to, p.perRow),
    [p.bytes, p.regions, p.hits, p.needleLength, p.from, p.to, p.perRow],
  )
  return (
    <div
      className="hex"
      role="group"
      tabIndex={0}
      aria-label={`${p.label}, ${p.hits.length === 0 ? 'no copy of your text' : `${p.hits.length} ${p.hits.length === 1 ? 'copy' : 'copies'} of your text`}`}
      style={{ ['--per-row' as string]: p.perRow }}
    >
      {rows.map((r) => (
        <div className="hex-row" key={r.offset}>
          <span className="hex-bytes">
            <Runs runs={r.hex} spaced />
          </span>
          <span className="hex-text" aria-hidden="true">
            <Runs runs={r.text} />
          </span>
        </div>
      ))}
    </div>
  )
}
