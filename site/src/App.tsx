import { useCallback, useState } from 'react'
import { Demo } from './components/Demo'
import { Explainer } from './components/Explainer'
import { loadEngine, type Engine } from './engine'
import { prepareSetup, setupFromDemo, type CrashSetup } from './state/crash'
import { useEngine } from './state/hooks'
import { EXAMPLE, checkSecret } from './state/model'
import { useDemo } from './state/useDemo'

const REPO = 'https://github.com/Shashank1775/Cadi-DB'

export function App() {
  const { engine, error } = useEngine()
  const demo = useDemo(engine)
  const [text, setText] = useState(EXAMPLE)
  const { view } = demo
  const [second, setSecond] = useState<Promise<Engine> | null>(null)

  // After a purge the test replays the visitor's own purge. Before that it runs a small
  // prepared purge of their text in a second copy of the engine, so the demo is untouched.
  const prepare = useCallback(async (): Promise<CrashSetup | null> => {
    const d = demo.demo.current
    if (engine && d && view?.phase === 'purged' && d.purgeContext && view.secret)
      return setupFromDemo(engine, view.secret, d.purgeContext, d.purgeTraceLength)
    const other = await (second ?? loadEngine())
    if (!second) setSecond(Promise.resolve(other))
    return prepareSetup(other, checkSecret(text) === null ? text : EXAMPLE)
  }, [engine, demo.demo, view, second, text])

  return (
    <>
      <header className="site-header">
        <h1>Cadi DB</h1>
        <nav aria-label="Main">
          <a href="#how">How it works</a>
          <a href={REPO}>GitHub</a>
        </nav>
      </header>
      <main>
        <Demo ready={engine !== null && view !== null} failure={error} text={text} setText={setText} c={demo} />
        <Explainer prepare={prepare} />
      </main>
      <footer className="site-footer">
        <div>
          <span>Built by Shashank Lahoti</span>
          <span className="footer-links">
            <a href="https://shashanklahoti.vercel.app">Website</a>
            <a href="https://github.com/Shashank1775">GitHub</a>
          </span>
        </div>
      </footer>
    </>
  )
}
