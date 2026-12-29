import { useMemo, useState } from 'react'
import { regions as parseRegions } from '../format'
import { previewRange } from '../state/hex'
import type { DiskFile, RewrittenFile } from '../state/model'
import { formatBytes } from '../state/text'
import { HexView } from './HexView'

const PAGE = 4096
const encoder = new TextEncoder()

export interface FileRowProps {
  file: DiskFile
  secret: string | null
  /** The database says the key is not found, yet the file holds the text. */
  stillThere: boolean
  rewrittenFrom?: RewrittenFile
  perRow: number
  open: boolean
  onToggle: () => void
}

const KINDS = { log: 'Log', table: 'Data file', manifest: 'List of files' } as const

/** One file as a row of the list. Opening it shows its raw bytes. */
export function FileRow({ file, secret, stillThere, rewrittenFrom, perRow, open, onToggle }: FileRowProps) {
  const { info, bytes, hits } = file
  const [expanded, setExpanded] = useState(false)
  const [page, setPage] = useState<number | null>(null)
  const regions = useMemo(
    () => (open && info.kind !== 'manifest' ? parseRegions(info.kind, bytes) : []),
    [open, info.kind, bytes],
  )
  const needleLength = secret ? encoder.encode(secret).length : 0

  const pages = Math.max(1, Math.ceil(bytes.length / PAGE))
  const shownPage = page ?? Math.min(pages - 1, Math.floor((hits[0] ?? 0) / PAGE))
  const [from, to] = expanded
    ? [shownPage * PAGE, Math.min(bytes.length, (shownPage + 1) * PAGE)]
    : previewRange(bytes.length, hits[0] ?? null, perRow)

  const notes: string[] = []
  if (hits.length > 0) notes.push('Contains your text')
  if (rewrittenFrom) notes.push('New copy without your text')

  return (
    <li className="file">
      <button type="button" className="file-head" aria-expanded={open} onClick={onToggle}>
        <span className="file-name">{info.name}</span>
        <span className="file-kind">{KINDS[info.kind]}</span>
        <span className={stillThere ? 'file-note file-note-still' : 'file-note'}>{notes.join('. ')}</span>
        <span className="file-size">{formatBytes(info.size)}</span>
      </button>
      {open && (
        <div className="file-body">
          {bytes.length === 0 ? (
            <p className="empty">Empty file.</p>
          ) : (
            <>
              <HexView
                bytes={bytes}
                regions={regions}
                hits={hits}
                needleLength={needleLength}
                from={from}
                to={to}
                perRow={perRow}
                label={`Raw bytes of ${info.name}`}
              />
              <div className="file-foot">
                {bytes.length > perRow * 6 && (
                  <button type="button" className="text-button" aria-expanded={expanded} onClick={() => setExpanded((e) => !e)}>
                    {expanded ? 'Show fewer rows' : 'Show whole file'}
                  </button>
                )}
                {expanded && pages > 1 && (
                  <span className="pager">
                    <button type="button" className="text-button" disabled={shownPage === 0} onClick={() => setPage(shownPage - 1)}>
                      Earlier 4 KB
                    </button>
                    <span className="pager-pos">
                      bytes {from.toLocaleString('en-US')} to {to.toLocaleString('en-US')} of {bytes.length.toLocaleString('en-US')}
                    </span>
                    <button type="button" className="text-button" disabled={shownPage >= pages - 1} onClick={() => setPage(shownPage + 1)}>
                      Later 4 KB
                    </button>
                  </span>
                )}
              </div>
            </>
          )}
        </div>
      )}
    </li>
  )
}
