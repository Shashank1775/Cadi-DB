import type { CrashSetup } from '../state/crash'
import { PowerTest } from './PowerTest'

const REPO = 'https://github.com/Shashank1775/Cadi-DB'

export function Explainer({ prepare }: { prepare: () => Promise<CrashSetup | null> }) {
  return (
    <article id="how" className="explainer">
      <section>
        <h2>How I got here</h2>
        <p>
          I interned at Cadi, a company that resells overstock. Their inventory data is mostly
          writes: every sale, scan, move and price change is something new to save. So after the
          internship I wrote a database built for that, from scratch, in C++.
        </p>
        <p>
          It’s fast because it never goes back to change old data. It only adds to the end. If you
          update something, it writes the new value and ignores the old one. If you delete
          something, it writes a little note that says “this is deleted.”
        </p>
      </section>
      <section>
        <h2>The catch</h2>
        <p>
          The old value is still sitting in the file. It goes away when the database gets around to
          cleaning up, and if nothing else is being written, that could be never. Other databases
          built this way, like RocksDB and Cassandra, have the same problem.
        </p>
        <p>
          Most of the time nobody cares. But if someone asks you to delete their data, “it’ll
          probably be gone at some point” isn’t a great answer.
        </p>
      </section>
      <section>
        <h2>What I did about it</h2>
        <p>
          I added a command called purge. It finds every file that has your data, makes a new copy
          of each one without it, switches over to the new copies, and deletes the old files. Then
          it checks again to make sure nothing is left.
        </p>
        <p>
          The tricky part is crashes. If the power goes out halfway through, you could end up with
          some files cleaned and some not. So before purge touches anything, it writes down what
          it’s about to do. If it gets cut off, the database reads that note when it starts back up
          and finishes the job.
        </p>
        <p>
          You can test that here. This runs a purge over and over, cuts the power at a different
          point each time, and checks what’s left.
        </p>
        <PowerTest prepare={prepare} />
      </section>
      <section>
        <h2>What it can’t do</h2>
        <p>
          It only cleans up the database’s own files. If you have a backup, your data is still in
          the backup. An SSD can also hang on to old data for a while after a file is deleted.
        </p>
        <p>
          If you want the details, here’s <a href={`${REPO}/blob/master/docs/PURGE.md`}>the full design</a>{' '}
          and <a href={REPO}>the code</a>.
        </p>
      </section>
    </article>
  )
}
