import { useState } from 'react'
import { EXAMPLE, MAX_LENGTH, checkSecret, diskAnswer, type DemoView, type Phase } from '../state/model'
import { plural } from '../state/text'
import type { useDemo } from '../state/useDemo'
import { Disk } from './Disk'
import { Receipt } from './Receipt'

type Controls = ReturnType<typeof useDemo>

/** One line that says what just happened and what to do next. */
const STEPS: Record<Phase, string> = {
  start: 'Type anything you like and press Save.',
  logged: 'Saving.',
  saved: 'Saved. The blue part under “Files on disk” is your text. Now press Delete.',
  deleted: 'The database says it’s gone, but your text is still in the file. Press Purge.',
  purged: 'Now it’s gone from the file too, and everyone else’s data is still there.',
}

function Answers({ view }: { view: DemoView }) {
  const found = view.dbAnswer !== null
  const before = view.phase === 'start'
  const disk = diskAnswer(view.files, found)
  let diskText = before ? 'Nothing yet' : 'Gone'
  let diskClass = before ? 'answer' : 'answer answer-clear'
  if (disk.kind !== 'none') {
    const more = disk.names.length > 1 ? ` and ${plural(disk.names.length - 1, 'other')}` : ''
    diskText = `${disk.kind === 'still' ? 'Still in' : 'In'} ${disk.names[0]}${more}`
    diskClass = disk.kind === 'still' ? 'answer answer-still' : 'answer'
  }
  return (
    <div className="answers">
      <section className="answer" aria-labelledby="ask-label">
        <h2 id="ask-label">What the database says</h2>
        <p className="answer-value" aria-live="polite" aria-atomic="true">
          {found ? `“${view.dbAnswer}”` : before ? 'Nothing yet' : 'Not found'}
        </p>
      </section>
      <section className={diskClass} aria-labelledby="look-label">
        <h2 id="look-label">What’s actually on disk</h2>
        <p className="answer-value" aria-live="polite" aria-atomic="true">
          {diskText}
        </p>
      </section>
    </div>
  )
}

export function Demo({
  ready,
  failure,
  text,
  setText,
  c,
}: {
  ready: boolean
  failure: string | null
  text: string
  setText: (t: string) => void
  c: Controls
}) {
  const [touched, setTouched] = useState(false)
  const { view, busy } = c
  const phase = view?.phase ?? 'start'
  const typedProblem = checkSecret(text)
  const message = c.problem ?? (touched ? typedProblem : null)

  const can = {
    save: ready && phase === 'start' && !busy && typedProblem === null,
    remove: ready && phase === 'saved' && !busy,
    purge: ready && phase === 'deleted' && !busy,
  }
  const next = phase === 'start' ? 'save' : phase === 'saved' ? 'remove' : phase === 'deleted' ? 'purge' : null
  const buttons = [
    ['save', 'Save', () => c.save(text)],
    ['remove', 'Delete', c.remove],
    ['purge', 'Purge', c.purge],
  ] as const

  return (
    <div className="demo">
      <div className="demo-left">
        <form onSubmit={(e) => e.preventDefault()}>
          <label htmlFor="secret">Type a secret</label>
          <input
            id="secret"
            type="text"
            value={text}
            maxLength={MAX_LENGTH}
            autoComplete="off"
            spellCheck={false}
            readOnly={phase !== 'start'}
            aria-describedby="step"
            onChange={(e) => {
              setTouched(true)
              c.setProblem(null)
              setText(e.target.value)
            }}
          />
          <div className="buttons">
            {buttons.map(([name, label, run]) => (
              <button
                key={name}
                type="button"
                className={next === name && can[name] ? 'button button-primary' : 'button'}
                disabled={!can[name]}
                onClick={run}
              >
                {label}
              </button>
            ))}
            <button
              type="button"
              className="text-button"
              disabled={!ready || busy}
              onClick={() => {
                c.restart()
                setText(EXAMPLE)
                setTouched(false)
              }}
            >
              Start over
            </button>
          </div>
          <p id="step" className="step" role="status">
            {failure ? '' : !view ? 'Starting the database.' : (message ?? STEPS[phase])}
          </p>
        </form>

        {failure && (
          <p className="failure" role="alert">
            The engine could not start: {failure}. This page needs WebAssembly, which current
            versions of Firefox, Chrome and Safari have.
          </p>
        )}

        {view && <Answers view={view} />}
        {view?.receipt && <Receipt data={view.receipt} />}
      </div>

      <section className="panel" aria-labelledby="files-title">
        <h2 id="files-title">Files on disk</h2>
        <Disk view={view} />
      </section>
    </div>
  )
}
