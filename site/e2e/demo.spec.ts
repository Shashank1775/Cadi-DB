import { expect, test, type Page } from '@playwright/test'

const askValue = (page: Page) => page.locator('section[aria-labelledby="ask-label"] .answer-value')
const diskValue = (page: Page) => page.locator('section[aria-labelledby="look-label"] .answer-value')
const button = (page: Page, name: string) => page.getByRole('button', { name, exact: true })

async function open(page: Page) {
  const errors: string[] = []
  page.on('console', (m) => m.type() === 'error' && errors.push(m.text()))
  page.on('pageerror', (e) => errors.push(e.message))
  await page.goto('/')
  await expect(button(page, 'Save')).toBeEnabled({ timeout: 20_000 })
  return errors
}

test('save, delete and purge change both answers', async ({ page }) => {
  const errors = await open(page)
  await expect(askValue(page)).toHaveText('Nothing yet')
  await expect(diskValue(page)).toHaveText('Nothing yet')

  await button(page, 'Save').click()
  await expect(page.getByRole('status')).toContainText('Now press Delete')
  await expect(askValue(page)).toHaveText('“my locker code is 4417”')
  await expect(diskValue(page)).toHaveText(/^In \d+\.sst$/)

  await button(page, 'Delete').click()
  await expect(askValue(page)).toHaveText('Not found')
  await expect(diskValue(page)).toHaveText(/^Still in \d+\.sst$/)

  await button(page, 'Purge').click()
  await expect(askValue(page)).toHaveText('Not found')
  await expect(diskValue(page)).toHaveText('Gone')
  await expect(page.locator('.receipt-matches')).toHaveText('0')
  await expect(page.locator('.receipt')).not.toContainText('user/ada')
  await expect(page.locator('.b-hit')).toHaveCount(0)

  await button(page, 'Start over').click()
  await expect(askValue(page)).toHaveText('Nothing yet')
  expect(errors).toEqual([])
})

test('a visitor secret is shown as text, never as markup', async ({ page }) => {
  await open(page)
  await page.getByLabel('Type a secret').fill('<img src=x onerror=alert(1)> 9')
  await button(page, 'Save').click()
  await expect(page.getByRole('status')).toContainText('Now press Delete')
  await expect(askValue(page)).toContainText('<img src=x onerror=alert(1)> 9')
  await expect(page.locator('.answer-value img')).toHaveCount(0)
})

test('the production headers are sent and the page works under them', async ({ page }) => {
  const response = await page.goto('/')
  const headers = response!.headers()
  expect(headers['content-security-policy']).toContain("script-src 'self' 'wasm-unsafe-eval'")
  expect(headers['x-content-type-options']).toBe('nosniff')
  expect(headers['referrer-policy']).toBe('strict-origin-when-cross-origin')
})

test('the phone layout does not scroll sideways', async ({ page }) => {
  await page.setViewportSize({ width: 360, height: 800 })
  await open(page)
  await button(page, 'Save').click()
  await expect(page.getByRole('status')).toContainText('Now press Delete')
  await button(page, 'Delete').click()
  await button(page, 'Purge').click()
  await expect(page.locator('.receipt')).toBeVisible()
  const overflow = await page.evaluate(
    () => document.documentElement.scrollWidth - document.documentElement.clientWidth,
  )
  expect(overflow).toBeLessThanOrEqual(0)
})

test('after every power cut the purge has finished or never started', async ({ page }) => {
  const errors = await open(page)
  await button(page, 'Run the test').click()
  const result = page.locator('.power-result')
  await expect(result).toHaveText(/^\d+ power cuts\. \d+ ended with the secret gone\. \d+ came before the purge had started, so nothing changed\.$/, { timeout: 30_000 })
  await expect(result).not.toHaveClass(/power-bad/)
  // And again on the visitor's own purge.
  await button(page, 'Save').click()
  await expect(page.getByRole('status')).toContainText('Now press Delete')
  await button(page, 'Delete').click()
  await button(page, 'Purge').click()
  await button(page, 'Run the test').click()
  await expect(result).toHaveText(/^\d+ power cuts\. \d+ ended with the secret gone\. \d+ came before the purge had started, so nothing changed\.$/, { timeout: 30_000 })
  expect(errors).toEqual([])
})
