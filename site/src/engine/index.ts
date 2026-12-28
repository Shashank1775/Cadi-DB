// Loads the engine compiled to WebAssembly (see wasm/bindings.cpp and wasm/build.sh) and
// gives it the types from types.ts.
import createCadi from './wasm/cadi.js'
import wasmUrl from './wasm/cadi.wasm?url'
import type { Engine, EngineOptions } from './types'

export type * from './types'
export { SURVIVALS } from './types'

const DEFAULT_OPTIONS: EngineOptions = {
  sync: 'always',
  memtableBytes: 64 * 1024,
  maxTableBytes: 128 * 1024,
}

const isNode = typeof process !== 'undefined' && !!process.versions?.node

/** Compiles the module and returns a fresh engine with an empty database. */
export async function loadEngine(): Promise<Engine> {
  // Under Node the module finds cadi.wasm next to cadi.js. In a browser the bundler has to
  // be told where it put the file.
  const module = await createCadi(isNode ? {} : { locateFile: () => wasmUrl })
  const native = new module.Engine() as Engine
  native.reset(DEFAULT_OPTIONS)
  return native
}
