import { useEffect, useState } from 'react'
import { loadEngine, type Engine } from '../engine'

let first: Promise<Engine> | null = null

/** One engine for the demo. StrictMode runs effects twice, so the promise is shared. */
export function useEngine(): { engine: Engine | null; error: string | null } {
  const [engine, setEngine] = useState<Engine | null>(null)
  const [error, setError] = useState<string | null>(null)
  useEffect(() => {
    first ??= loadEngine()
    let live = true
    first.then(
      (e) => live && setEngine(e),
      (e: unknown) => live && setError(e instanceof Error ? e.message : String(e)),
    )
    return () => {
      live = false
    }
  }, [])
  return { engine, error }
}

export function useMedia(query: string): boolean {
  const [matches, setMatches] = useState(() => window.matchMedia(query).matches)
  useEffect(() => {
    const m = window.matchMedia(query)
    const on = () => setMatches(m.matches)
    m.addEventListener('change', on)
    on()
    return () => m.removeEventListener('change', on)
  }, [query])
  return matches
}
