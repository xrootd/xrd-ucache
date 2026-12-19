// Counters + log2 latency histograms. These are a correctness
// surface — external tooling consumes them — and are tested as such.
//
// Thread-safety: all mutation is on std::atomic with relaxed ordering
// (monotonic counters; exact cross-counter consistency is not required).
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace ucache {

class Tracer; // sampled IO tracer (Trace.h)

// log2-bucketed histogram of a magnitude — microsecond durations, or bytes:
// bucket i holds samples with floor(log2(v)) == i (bucket 0: v <= 1);
// 40 buckets cover ~13 days, or 1 TiB.
struct Histogram {
  static constexpr int kBuckets = 40;
  std::atomic<uint64_t> b[kBuckets] = {};

  void add(uint64_t us) {
    int i = us <= 1 ? 0 : 63 - __builtin_clzll(us);
    if (i >= kBuckets)
      i = kBuckets - 1;
    b[i].fetch_add(1, std::memory_order_relaxed);
  }
  std::string toJson() const; // "[n0,n1,...]" trailing zeros trimmed
  bool empty() const {
    for (const auto& x : b)
      if (x.load(std::memory_order_relaxed))
        return false;
    return true;
  }
  // Every bucket back to zero (a forked child's own account starts empty).
  void clear() {
    for (auto& x : b)
      x.store(0, std::memory_order_relaxed);
  }
  // Adds another histogram's samples to this one, bucket by bucket.
  void addFrom(const Histogram& o) {
    for (int i = 0; i < kBuckets; ++i)
      if (const uint64_t n = o.b[i].load(std::memory_order_relaxed))
        b[i].fetch_add(n, std::memory_order_relaxed);
  }
};

struct Stats {
  std::atomic<uint64_t> opens{0};
  std::atomic<uint64_t> validationsFailed{0};
  // A source whose file size differs from the cached entry it would extend:
  // never mixed (docs/STATS.md).
  std::atomic<uint64_t> sizeDisagreements{0};
  // A URL whose path has a logical name met the name's entry with a copy of another size: that URL
  // got an entry of its own (EntryNames.h keepOwnEntry; docs/STATS.md).
  std::atomic<uint64_t> nameSizeMismatches{0};
  std::atomic<uint64_t> hitBytes{0};
  std::atomic<uint64_t> missBytes{0};
  std::atomic<uint64_t> originBytes{0}; // post-rounding — the amplification numerator
  std::atomic<uint64_t> servedBytes{0};
  std::atomic<uint64_t> originReads{0};
  std::atomic<uint64_t> fetchesJoined{0}; // misses that joined an in-flight fetch
  // Prefetch (docs/STATS.md). Every gate that claims to measure prefetch
  // asserts these are not all zero.
  std::atomic<uint64_t> prefetchIssuedBytes{0};    // asked of the origin ahead of demand
  std::atomic<uint64_t> prefetchServedBytes{0};    // speculative pages the reader demanded
  std::atomic<uint64_t> prefetchRefetchedBytes{0}; //   ... of which a demand read fetched again
  std::atomic<uint64_t> prefetchDroppedUnread{0};  // speculative pages dropped never used
  std::atomic<uint64_t> prefetchLateBytes{0};      // arrived after the demand read had them
  std::atomic<uint64_t> prefetchParses{0};         // basket tables parsed
  std::atomic<uint64_t> prefetchBridgeBytes{0};    // padding fetched to join elements; never staged, never cached
  std::atomic<uint64_t> prefetchDisabled{0};       // 1 once this process switched itself off
  std::atomic<uint64_t> prefetchFetchErrors{0};    // read-ahead wire reads that failed (dropped, no breaker)
  std::atomic<uint64_t> originReadvs{0};
  std::atomic<uint64_t> pageWrites{0};
  std::atomic<uint64_t> crcFailures{0};
  std::atomic<uint64_t> metaCorrupt{0};
  std::atomic<uint64_t> evictedEntries{0};
  std::atomic<uint64_t> evictedBytes{0};
  std::atomic<uint64_t> failopenEvents{0};
  // Entries NOT admitted because every resident entry was still inside the
  // protection window (Config::inUseSeconds). Deliberately separate from
  // failopenEvents: that counter means something went wrong, and the benchmark
  // acceptance triple requires it to be zero. This is a capacity decision, and
  // the reads it declines to cache still succeed.
  std::atomic<uint64_t> admissionsBypassed{0};
  std::atomic<uint64_t> disabledHandles{0};
  // Handles opened for a copy (a copy tool or copy engine): served straight
  // from the origin and never cached; their bytes are in relayBytes.
  std::atomic<uint64_t> copierHandles{0};
  // Requests refused because they would have completed a copy of a file the
  // cache shows in another layout, sized from the origin (CopyGuard.h): the
  // copy fails instead of coming out corrupt.
  std::atomic<uint64_t> copiesRefused{0};
  // max_read_fraction: files a process decided to read straight from the
  // origin, and the bytes it fetched for their data and did not keep (also in
  // relayBytes).
  std::atomic<uint64_t> directReadFiles{0};
  std::atomic<uint64_t> directReadBytes{0};
  // Open-retry (docs/STATS.md):
  std::atomic<uint64_t> openRetries{0};          // transient open failures re-attempted
  std::atomic<uint64_t> openRetriesExhausted{0}; // opens that gave up after the budget
  // Origin opens (docs/STATS.md): every attempt the plugin watched -- the
  // reader's relayed opens and the cache's own -- and how many failed.
  std::atomic<uint64_t> originOpenAttempts{0};
  std::atomic<uint64_t> originOpenFailures{0};
  // Origin failures, opens and reads, by their provisional class (OpenPolicy.h
  // FailureClass, kClient first): client, site, notfound, data, expired, other.
  std::atomic<uint64_t> originFailures[6] = {};
  // Record lines (origin opens and failures) dropped because the queue that
  // holds them until the next checkpoint was full.
  std::atomic<uint64_t> recordsDropped{0};
  // Opens at another site (failover, docs/STATS.md): attempts made
  // at another site, opens that succeeded after one, opens that failed at
  // every site they tried, and attempts that passed the open deadline.
  std::atomic<uint64_t> openFailovers{0};
  std::atomic<uint64_t> opensRecovered{0};
  std::atomic<uint64_t> opensFailedEverywhere{0};
  std::atomic<uint64_t> openDeadlineExpiries{0};
  // Locate requests made to find another copy, and copies on tape passed over.
  std::atomic<uint64_t> failoverLocates{0};
  std::atomic<uint64_t> offlineCopiesSkipped{0};
  // Bytes the checks made at a reader's open read of the copy the open took, kept in the file's
  // entry (whole pages; also counted in origin_bytes): the reader's own reads of them are served
  // from the cache.
  std::atomic<uint64_t> openCheckBytesKept{0};
  // Cache entries dropped because what they hold came from a bad copy: an entry made before the
  // checks existed whose stored header states an end past its stored size, or an entry holding
  // bytes from a copy that a check then found bad.
  std::atomic<uint64_t> badEntriesDropped{0};
  // Servers asked for the name of their site (failover), and the asks that gave none
  // (none configured, an error, no answer in time): those servers' site is their domain.
  std::atomic<uint64_t> siteNameQueries{0};
  std::atomic<uint64_t> siteNamesMissing{0};
  // failover: servers asked for their role, those that reported a redirector's
  // (the switch on for their files), and those that gave none (an error, no answer in time).
  std::atomic<uint64_t> roleQueries{0};
  std::atomic<uint64_t> roleRedirectors{0};
  std::atomic<uint64_t> roleUnanswered{0};
  // Requests made where no move may be waited for (a client callback thread), before their handle
  // had the file's map, made again on the open-wait pool (failover).
  std::atomic<uint64_t> requestsParkedForParse{0};
  // Remembering sources that failed (failover): servers marked for a fault of their own
  // or a stall while other sites answered, marks cleared by a success, copies proven missing, and
  // listed copies tried after the others for a mark.
  std::atomic<uint64_t> siteFaultsMarked{0};
  std::atomic<uint64_t> siteMarksCleared{0};
  std::atomic<uint64_t> copyFaultsMarked{0};
  std::atomic<uint64_t> markedCopiesLast{0};
  // Copies at a host the URL's tried= asks to avoid, by pattern (failover): opens
  // that landed there and were refused before anything was read, and listed copies not tried.
  std::atomic<uint64_t> hostsAvoided{0};
  // Replica tier (docs/STATS.md):
  // Of earlier releases' compact replicas, no longer made or served: always 0.
  std::atomic<uint64_t> replicaOpens{0};
  std::atomic<uint64_t> replicaPublished{0};
  std::atomic<uint64_t> replicaInvalid{0};      // quarantined at open (stale/torn)
  std::atomic<uint64_t> replicaCrcFailures{0};  // overlay page CRC mismatches
  std::atomic<uint64_t> replicaPunchedBytes{0}; // v1 bytes reclaimed by punch
  std::atomic<uint64_t> replicaOrphansSwept{0}; // orphaned replica files removed
  // Workflow observability counters. Serve side:
  std::atomic<uint64_t> filesOpened{0};       // DISTINCT keys opened this process
  std::atomic<uint64_t> ramHitBytes{0};       // hit bytes served from staged RAM
  std::atomic<uint64_t> firstTouchBytes{0};   // byte-tier bytes served for the FIRST time
                                              // within an entry's in-process lifetime —
                                              // served/first_touch = within-open re-read
                                              // factor; reopen loops show in opens/file
  std::atomic<uint64_t> hitDiskReads{0};      // physical .data preads on the hit path
                                              // (one per COALESCED run of resident
                                              // pages, not one per page)
  std::atomic<uint64_t> hitDiskBytes{0};
  std::atomic<uint64_t> hitDiskSeq{0};        // preads starting at the previous pread's end
  std::atomic<uint64_t> replicaBytesServed{0}; // bytes served from slot-store records
  // Cold replica run: a file's replica created on its first pass.
  std::atomic<uint64_t> coldReplicaFiles{0};             // files served in the cold-run layout
  std::atomic<uint64_t> coldReplicaInBytes{0};   // original basket bytes converted
  std::atomic<uint64_t> coldReplicaOutBytes{0};  // converted record bytes staged
  std::atomic<uint64_t> coldReplicaBaskets{0}; // staged as ZSTD-1, or uncompressed
  std::atomic<uint64_t> coldReplicaBasketsKept{0};      // kept as stored (did not fit, unlisted, undecodable)
  // check_origin_integrity (docs/STATS.md): baskets and pages from the origin
  // whose own checksum held, failed (never kept or served), or that carry none.
  std::atomic<uint64_t> originChecksPassed{0};
  std::atomic<uint64_t> originChecksFailed{0};
  std::atomic<uint64_t> originChecksNone{0};
  // parts of a fetch the check could not judge (a decode job out of memory): served, never kept
  std::atomic<uint64_t> originChecksUnjudged{0};
  // fetches the check could not be made on, the file's map not to be had (its parse failed or
  // threw): served unchecked, never kept
  std::atomic<uint64_t> originChecksSkipped{0};
  // baskets a first pass's conversion did not decode (a codec not converted): their check not made
  std::atomic<uint64_t> originChecksNotExamined{0};
  std::atomic<uint64_t> coldReplicaConvertUs{0};        // time spent converting, summed over threads
  std::atomic<uint64_t> coldReplicaDeclined{0};  // replicas not published (no room, or failed)
  std::atomic<uint64_t> coldReplicaSkipped{0};   // files whose own content declined the first pass
  std::atomic<uint64_t> coldReplicaWaits{0};     // first-pass waits for the writes
  std::atomic<uint64_t> coldReplicaWaitUs{0};    // ... and how long, summed
  std::atomic<uint64_t> coldReplicaCompleted{0}; // baskets taken along to complete clusters
  std::atomic<uint64_t> coldReplicaCompletedBytes{0}; // ... their original bytes
  std::atomic<uint64_t> fillCompleted{0};             // the same for byte-cache fills
  std::atomic<uint64_t> fillCompletedBytes{0};        // ... the bytes kept for them
  std::atomic<uint64_t> slowCacheEpisodes{0};    // times the cache disk was too slow to be filled
  std::atomic<uint64_t> slowCacheUs{0};          // ... and how long, summed
  std::atomic<uint64_t> fillNotKeptBytes{0};     // byte-cache fill bytes not kept meanwhile
  std::atomic<uint64_t> coldOriginFailures{0};   // first-pass origin reads that failed (each asked again)
  std::atomic<uint64_t> slotMapsMade{0};      // mixed maps this process made
  std::atomic<uint64_t> slotMapOpens{0};      // handles given a mixed map at open
  std::atomic<uint64_t> slotMapFull{0};       // maps not made: no free place for one
  std::atomic<uint64_t> slotMapRefused{0};    // reads refused: in a map's range no longer valid
  std::atomic<uint64_t> slotCrcFailures{0};   // stored slot records that failed their check
  std::atomic<uint64_t> slotReadFallbacks{0}; // merged record reads that failed, read again one by one
  std::atomic<uint64_t> replicaDirectReads{
      0}; // slot-store reads made with direct I/O (replica_direct_io)
  std::atomic<uint64_t> slotPagesDecoded{0};  // RNTuple pages decoded from their stored record to serve them
  std::atomic<uint64_t> keptReads{0};         // kept-as-stored baskets read from the byte cache
  std::atomic<uint64_t> keptReadBytes{0};     //   ... and their bytes
  // The serving pool (the executor every read is posted to): tasks run, time
  // its threads spent running them, and the most tasks waiting at once.
  std::atomic<uint64_t> poolTasks{0};
  std::atomic<uint64_t> poolBusyUs{0};
  std::atomic<uint64_t> poolQueueHighWater{0};
  // Worker or timer threads of uCache's pools that could not be started (an address-space or
  // process limit): their tasks ran on other threads.
  std::atomic<uint64_t> poolThreadFailures{0};
  // How long reading threads waited on the cache (ReaderWait.h), per tier the
  // wait was charged to (ReaderWait::Tier: byte cache, an earlier release's
  // compact replica -- always 0 now --, slot store, origin), and how many
  // threads read through it.
  std::atomic<uint64_t> readerWaitUs[4] = {};
  std::atomic<uint64_t> readerThreads{0};
  std::atomic<uint64_t> replicaReads{0};      // physical .tdata preads (one per
                                              // coalesced run of overlay pages, so
                                              // re-reads of a page count again — the
                                              // byte tier's hitDiskReads analogue)
  std::atomic<uint64_t> replicaReadBytes{0};  // bytes those preads moved (>= served:
                                              // whole overlay pages are checksummed)
  std::atomic<uint64_t> relayBytes{0};        // pass-through serves (cache never touched)
  std::atomic<uint64_t> readvChunks{0};       // chunks across all vector reads
  std::atomic<uint64_t> readvCalls{0};        // vector reads the cache handled
                                              // (chunks/calls = batch width)
  std::atomic<uint64_t> readvMixed{0};        // vector reads containing hits AND misses
  // Write side:
  std::atomic<uint64_t> flushRuns{0};         // coalesced pwrite runs
  std::atomic<uint64_t> flushRunBytes{0};
  std::atomic<uint64_t> bufferStalls{0};      // cap-triggered synchronous drains
  std::atomic<uint64_t> bufferStallUs{0};     // wall time writers spent inside them
  // Most cache-engaged handles open at once during this process. The origin's
  // delivery is a non-monotone function of concurrency, so a measurement taken
  // at one width says little about another: runs are only pooled across time
  // when this agrees, and a change in it is what re-arms measurement.
  std::atomic<uint64_t> handlesHighWater{0};
  // Most threads alive in this process at any sampled moment. A run's wall is
  // only interpretable against the width it ran at, and CPU time divided by
  // wall x this is the share of the machine that was actually computing.
  std::atomic<uint64_t> threadsHighWater{0};
  // Reads outstanding AT THE ORIGIN, and the most there ever were.
  //
  // This is the concurrency the origin sees, and its delivery rate is a
  // function of it -- one measured site gives 147, 1868 and 632 IOPS at 1, 16
  // and 64 concurrent streams, so not even monotone. Two runs at the same
  // value put the same load on the origin; two at different values are not
  // comparable, whatever their thread counts say. Counted where a read is
  // ISSUED to the origin and released at the TOP of its completion handler,
  // before the caller's own handler runs, so it spans the read rather than the
  // call that started it. Releasing at destruction instead would hold it
  // across the caller's handler, and a caller that starts its next read from
  // in there -- the shape that creates real concurrency -- would be counted as
  // two reads where it had one.
  //
  // A warm run reads 0, correctly: nothing was outstanding at the origin
  // because nothing went there.
  std::atomic<uint64_t> originReadsInFlight{0};
  std::atomic<uint64_t> originReadsInFlightHighWater{0};
  // SUPERSEDED, kept only so the old name is not silently reused for the new
  // meaning: this counted reads being HANDED OFF at once.
  //
  // DEAD. Nothing increments either of these, anywhere, so both are emitted as
  // a permanent zero. They are kept only so the old NAME is not silently
  // reused for the new meaning, and emitted only so a consumer parsing the
  // record does not lose a key it has always seen.
  //
  // What it used to count was reads being SET UP at once, which is not what
  // sets the origin's delivery rate: every route dispatches and returns while
  // a synchronous caller blocks above this library, so it spanned the handoff
  // rather than the read, and a job with thirty-two reads genuinely in flight
  // could report a handful. Measuring the real thing meant counting down in
  // the completion handlers on every route -- a change to the read path, which
  // was then made. The counter above is that measurement; use it.
  //
  // An earlier version of this comment described the change as still to come,
  // and stayed that way after it had been made.
  std::atomic<uint64_t> readsInFlight{0};
  std::atomic<uint64_t> readsInFlightHighWater{0};
  Histogram hitReadUs;
  Histogram missReadUs;
  Histogram originRtUs;    // the cache's own origin reads, issue to completion
  // Relayed (pass-through) reads, issue to completion: the origin's answer
  // times on the route that bypasses the cache. Kept apart from originRtUs,
  // which counts the cache's own fetches and nothing else.
  Histogram relayRtUs;
  Histogram openUs;        // open-to-completion for cache-engaged handles
  Histogram replicaReadUs; // earlier releases' compact-replica serve spans (unused)
  Histogram flushWriteUs;  // per coalesced flush pwrite
  Histogram metaFlushUs;   // sidecar store spans
  // Size histograms (log2 BYTES, same bucketing as the µs ones). The pair
  // that makes read shape visible: what the client asks for vs what the
  // cache disk is actually asked for.
  Histogram reqReadBytes;     // per request arriving at the plugin (Read, readv chunk)
  Histogram hitReadSize;      // per byte-tier pread
  Histogram replicaReadSize;  // per replica-tier pread
  Histogram slotReadUs;       // per stored slot record read (pread and check)
  Histogram coldRequestUs;    // per first-pass request, arrival to answer
  Histogram poolQueueUs;      // per serving-pool task, time waiting in the queue
  Histogram originOpenUs;     // per origin open attempt, issue to completion

  // Set once at store init when `trace = io`; null = off.
  // Not dumped; carried here so every path that has Stats& can trace.
  Tracer* tracer = nullptr;

  // JSON object body (no braces): `"opens":1,...,"hist_hit_read_us":[...]`.
  // CacheStore composes the full stats line (adds ts/host/pid/entries).
  std::string toJsonBody() const;
};

// Cumulative counters summed across process stats files, for the CLI
// `stats`/`status`. Counters are monotonic cumulative snapshots, so the LAST
// line of each file supersedes earlier ones; totals sum the last line per file.
struct StatsTotals {
  int files = 0;
  uint64_t prefetchIssuedBytes = 0, prefetchServedBytes = 0, prefetchRefetchedBytes = 0,
           prefetchDroppedUnread = 0, prefetchLateBytes = 0, prefetchParses = 0,
           prefetchBridgeBytes = 0, prefetchDisabled = 0,
           prefetchFetchErrors = 0;
  uint64_t opens = 0, validationsFailed = 0, sizeDisagreements = 0, nameSizeMismatches = 0, hitBytes = 0, missBytes = 0, originBytes = 0,
           servedBytes = 0, originReads = 0, fetchesJoined = 0, originReadvs = 0, pageWrites = 0, crcFailures = 0,
           metaCorrupt = 0, evictedEntries = 0, evictedBytes = 0, failopenEvents = 0,
           admissionsBypassed = 0, copierHandles = 0, copiesRefused = 0, directReadFiles = 0,
           directReadBytes = 0,
           openRetries = 0, openRetriesExhausted = 0,
           replicaOpens = 0, replicaPublished = 0, replicaInvalid = 0, replicaCrcFailures = 0,
           replicaPunchedBytes = 0, replicaOrphansSwept = 0;
  // Workflow counters:
  uint64_t handlesHighWater = 0, threadsHighWater = 0, readsInFlightHighWater = 0,
           originReadsInFlightHighWater = 0;
  uint64_t filesOpened = 0, ramHitBytes = 0, firstTouchBytes = 0, hitDiskReads = 0,
           hitDiskBytes = 0, hitDiskSeq = 0, replicaBytesServed = 0, replicaReads = 0,
           coldReplicaFiles = 0, coldReplicaInBytes = 0, coldReplicaOutBytes = 0,
           coldReplicaBaskets = 0, coldReplicaBasketsKept = 0, coldReplicaConvertUs = 0,
           originChecksPassed = 0, originChecksFailed = 0, originChecksNone = 0,
           originChecksUnjudged = 0, originChecksSkipped = 0, originChecksNotExamined = 0,
           coldReplicaDeclined = 0, coldReplicaSkipped = 0, coldReplicaWaits = 0,
           coldReplicaWaitUs = 0, coldReplicaCompleted = 0, coldReplicaCompletedBytes = 0,
           fillCompleted = 0, fillCompletedBytes = 0, slowCacheEpisodes = 0, slowCacheUs = 0,
           fillNotKeptBytes = 0, slotMapsMade = 0, slotMapOpens = 0, slotMapFull = 0,
           replicaReadBytes = 0, relayBytes = 0, readvChunks = 0, readvCalls = 0, readvMixed = 0,
           flushRuns = 0, flushRunBytes = 0, bufferStalls = 0, bufferStallUs = 0;
  uint64_t originOpenAttempts = 0, originOpenFailures = 0, recordsDropped = 0;
  uint64_t openFailovers = 0, opensRecovered = 0, opensFailedEverywhere = 0,
           openDeadlineExpiries = 0, failoverLocates = 0, offlineCopiesSkipped = 0,
           openCheckBytesKept = 0, badEntriesDropped = 0, siteNameQueries = 0,
           siteNamesMissing = 0, requestsParkedForParse = 0, siteFaultsMarked = 0,
           siteMarksCleared = 0, copyFaultsMarked = 0, markedCopiesLast = 0, hostsAvoided = 0;
  uint64_t roleQueries = 0, roleRedirectors = 0, roleUnanswered = 0;
  uint64_t originFailures[6] = {}; // client, site, notfound, data, expired, other
  // Histogram bucket sums (log2 µs), for CLI percentile rendering:
  std::vector<uint64_t> histHitRead, histOriginRt, histOpen, histReplicaRead, histFlushWrite,
      histOriginOpen;
  // … and log2 bytes, for the read-shape block:
  std::vector<uint64_t> histReqRead, histHitReadSize, histReplicaReadSize;
  // True when the summed files do NOT all use the same counter vocabulary —
  // i.e. some were written before reads were coalesced (hit_disk_reads counted
  // PAGES) and some after (it counts RUNS). Summing those is meaningless, so
  // derived per-read figures must be suppressed rather than printed.
  bool schemaMixed = false;
};
// Sums the last JSON line of every <statsDir>/*.jsonl. Missing dir => zeros.
StatsTotals aggregateStats(const std::string& statsDir);

} // namespace ucache
