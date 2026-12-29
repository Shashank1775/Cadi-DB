import type { ReceiptView } from '../state/model'

/** What the purge did. The copies are counted by this page in the raw bytes of every file. */
export function Receipt({ data }: { data: ReceiptView }) {
  return (
    <section className="receipt" id="receipt" aria-labelledby="receipt-title">
      <h2 id="receipt-title">Receipt</h2>
      <dl>
        <dt>Copies of your text before</dt>
        <dd>{data.matchesBefore}</dd>
        <dt>Copies now</dt>
        <dd className="receipt-matches">{data.matchesAfter}</dd>
        <dt>Files cleaned up</dt>
        <dd>{data.receipt.rewritten.length}</dd>
      </dl>
    </section>
  )
}
