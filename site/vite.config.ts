import react from '@vitejs/plugin-react'
import { defineConfig } from 'vitest/config'
import vercel from './vercel.json' with { type: 'json' }

// The same headers the host sends, so `vite preview` (and the e2e run) checks that the page
// works under them.
const headers = Object.fromEntries(
  vercel.headers
    .find((h) => h.source === '/(.*)')!
    .headers.map((h) => [h.key, h.value]),
)

// base './' keeps asset URLs relative, so the build works from any path.
export default defineConfig({
  base: './',
  plugins: [react()],
  preview: { headers },
  test: { include: ['src/**/*.test.ts'] },
})
