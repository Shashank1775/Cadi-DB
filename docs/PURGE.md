# How Purge works

`Delete` makes a key disappear from reads. `Purge` makes it disappear from the files.

## The problem

An LSM tree never edits a file in place. `Delete("user/1")` writes a small marker called a
tombstone, and reads that find the tombstone answer "not found". The old value is still in
whichever file it was written to. It goes away only when a compaction happens to merge that file
with the tombstone, which depends on how much *other* data gets written. On an idle database that
can be never.

The blunt fix is `Compact`, which rewrites the whole database. Purge does the same job by rewriting
only the files that contain the key.

## The promise

`Purge(keys)` returns OK only when no file the database owns contains those keys or any value they
ever had. If the machine loses power at any point during a purge, then after the next `Open` either

- the purge never started, and the keys still have their old values, or
- the purge finished, and no file contains them.

There is no third outcome.

## The steps

1. **Mark.** Append one record to the write-ahead log that says "purge these keys", and fsync it.
   Readers treat it as a delete. This single record is the point of no return: before it is durable,
   the purge has not happened; after it, recovery will finish the job.
2. **Flush.** Write the in-memory table out as an SSTable and delete the old logs, because the logs
   contain the values too. The same atomic `MANIFEST` update that adds the new table also records the
   pending purge, so the intent is never only in a log that is about to be deleted.
3. **Find.** For each table, check its key range, then its Bloom filter, then the one block that
   could hold the key. Most tables are ruled out without reading any data.
4. **Rewrite.** Copy each table that has the key into a new file, leaving the key out.
5. **Swap.** One atomic `MANIFEST` update replaces the old tables with the new ones and clears the
   pending purge.
6. **Wait and check.** Wait until no reader still has an old file open, unlink the old files, fsync
   the directory, and look again to confirm that nothing is left. Then return the receipt.

## Why rewrite tables one by one instead of merging them?

Reads trust the order of tables: the newest table that has a key wins. A merged table has to take one
position in that order, so merging table 9 with table 2 while leaving table 5 alone could make an old
value from table 2 hide a newer one in table 5. Compaction avoids this by only merging neighbours.

Purge cannot choose its tables, because the key is wherever it is. So it never merges. Each table is
rewritten alone and keeps its place in the order (its `seq` and `tier`), which means no other key can
change its value.

The tombstone goes too. A tombstone may only be dropped when no older copy of the key is left for it
to hide, and that is exactly what the swap guarantees: the old copies and the tombstone disappear in
the same `MANIFEST` update.

## What if someone writes the key again during the purge?

A `Put` that commits after the mark is new data, and losing it would be a bug. The mark's position is
remembered as the `seq` of the table it was flushed into:

| Table | What Purge removes |
|---|---|
| older than the mark | every version of the key |
| the one the mark was flushed into | the key, unless its newest version is a `Put` (it came after the mark) |
| newer than the mark | nothing |

If compaction merges the mark's table with others before the purge gets to it, the position moves to
the merged table.

## What does it cost?

Purge rewrites one table for each place the key is found. Compaction limits tables to about 32 MiB by
splitting its output into several files with separate key ranges, so the cost depends on how many
versions of the key are lying around, not on the size of the database. Purging many keys in one call
is cheaper than one at a time, because a table that holds several of them is rewritten once.

Measurements are in [BENCHMARKS.md](../BENCHMARKS.md).

## How it is tested

`sim/sim_disk.h` watches every file operation the engine makes and works out what a power cut would
leave behind. The test takes a database, runs a purge, and then crashes it after every single disk
operation, in four ways: unsynced changes are lost, only file names survive, writes are torn in half,
or everything survives. Each time it opens what is left with the real engine, searches the raw bytes
of every file for the key and its values, and checks that all other keys are intact.

The [live demo](https://shashank1775.github.io/Cadi-DB/) runs the same crash simulator in the browser.

## What it does not cover

- **Copies outside the database.** Backups, replicas and file system snapshots keep what they have.
- **The storage device.** Unlinking a file frees its blocks; it does not erase them. An SSD may keep
  the old bytes until it reuses the cells. If that matters, encrypt the disk.
- **Memory.** Old values stay in the process's memory until it is reused.
- **Other keys.** If you copied the value under a different key, purge that key too.

## Prior work

[Lethe](https://arxiv.org/abs/2006.04777) (SIGMOD 2020) gives an LSM tree a deadline for making deletes
permanent by choosing which files to compact. Purge is simpler and more direct: it acts on specific
keys right away and reports when they are gone. Another approach is to encrypt each user's data with its own key and
delete the key, which also covers backups but means managing a key per user.
