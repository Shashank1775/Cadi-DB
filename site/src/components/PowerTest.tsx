import { useCallback, useEffect, useRef, useState } from 'react'
import { allCrashes, pointCount, summary, tally, type CrashSetup, type Outcome } from '../state/crash'
import { SURVIVALS } from '../engine'

/**
 * Cuts the power after every disk operation of a purge, in every failure mode, reopens what was
 * left with the real engine and checks each result.
 */
export function PowerTest({ prepare }: { prepare: () => Promise<CrashSetup | null> }) {
  const [text, setText] = useState('')
  const [bad, setBad] = useState(false)
  const [running, setRunning] = useState(false)
  const alive = useRef(true)
  useEffect(() => {
    alive.current = true
    return () => {
      alive.current = false
    }
  }, [])

  const run = useCallback(async () => {
    setRunning(true)
    setBad(false)
    setText('')
    const setup = await prepare()
    if (!setup || !alive.current) return setRunning(false)
    const total = pointCount(setup) * SURVIVALS.length
    const outcomes: Outcome[] = []
    const it = allCrashes(setup)
    const frame = () => {
      if (!alive.current) return
      const stop = performance.now() + 10
      for (let step = it.next(); !step.done; step = it.next()) {
        outcomes.push(step.value.verdict.outcome)
        if (performance.now() > stop) break
      }
      if (outcomes.length < total) {
        setText(`Cutting the power: ${outcomes.length} of ${total}`)
        requestAnimationFrame(frame)
        return
      }
      const t = tally(outcomes)
      setText(summary(t))
      setBad(t.broken > 0)
      setRunning(false)
    }
    requestAnimationFrame(frame)
  }, [prepare])

  return (
    <div className="power-test">
      <button type="button" className="button" disabled={running} onClick={run}>
        Run the test
      </button>
      <span className={bad ? 'power-result power-bad' : 'power-result'} aria-live="polite">
        {text}
      </span>
    </div>
  )
}
