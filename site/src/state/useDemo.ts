import { useCallback, useEffect, useRef, useState } from 'react'
import type { Engine } from '../engine'
import { Demo, type DemoView } from './model'

const LOG_PAUSE_MS = 600

/** Runs the demo's steps and tells React what the engine looks like after each one. */
export function useDemo(engine: Engine | null) {
  const demo = useRef<Demo | null>(null)
  const timer = useRef(0)
  const [view, setView] = useState<DemoView | null>(null)
  const [busy, setBusy] = useState(false)
  const [problem, setProblem] = useState<string | null>(null)

  useEffect(() => {
    if (!engine) return
    demo.current = new Demo(engine)
    setView(demo.current.view())
    return () => window.clearTimeout(timer.current)
  }, [engine])

  const refresh = () => setView(demo.current!.view())

  const save = useCallback((secret: string) => {
    const d = demo.current!
    const why = d.conflict(secret)
    setProblem(why)
    if (why) return
    d.save(secret)
    refresh()
    setBusy(true)
    timer.current = window.setTimeout(() => {
      d.moveToTable()
      refresh()
      setBusy(false)
    }, LOG_PAUSE_MS)
  }, [])

  const remove = useCallback(() => {
    demo.current!.remove()
    refresh()
  }, [])

  const purge = useCallback(() => {
    demo.current!.purge()
    refresh()
  }, [])

  const restart = useCallback(() => {
    window.clearTimeout(timer.current)
    demo.current!.restart()
    refresh()
    setBusy(false)
    setProblem(null)
  }, [])

  return { demo, view, busy, problem, setProblem, save, remove, purge, restart }
}
