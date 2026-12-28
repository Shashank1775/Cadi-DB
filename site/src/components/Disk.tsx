import { useEffect, useState } from 'react'
import type { DemoView, DiskFile } from '../state/model'
import { useMedia } from '../state/hooks'
import { FileRow } from './FileRow'

/** Every file as a row. The files that hold the secret, or were rewritten, show their bytes. */
export function Disk({ view }: { view: DemoView | null }) {
  const phones = useMedia('(max-width: 700px)')
  const perRow = phones ? 8 : 16
  const [override, setOverride] = useState<Record<string, boolean>>({})
  useEffect(() => {
    if (view?.phase === 'start') setOverride({})
  }, [view?.phase])

  if (!view) return <p className="empty">Starting the engine</p>

  const found = view.dbAnswer !== null
  const isOpen = (f: DiskFile): boolean =>
    override[f.info.name] ?? (f.hits.length > 0 || view.rewritten.has(f.info.name))

  return (
    <ul className="files">
      {view.files.map((file) => (
        <FileRow
          key={file.info.name}
          file={file}
          secret={view.secret}
          stillThere={!found && file.hits.length > 0}
          rewrittenFrom={view.rewritten.get(file.info.name)}
          perRow={perRow}
          open={isOpen(file)}
          onToggle={() => setOverride((o) => ({ ...o, [file.info.name]: !isOpen(file) }))}
        />
      ))}
    </ul>
  )
}
