// Runtime configuration. Three-level settings model:
//   built-in defaults
//     < ucache keys in the XrdCl plugin conf   (the user's DEFAULTS — the one
//                                               hand-edited file)
//     < <cacheDir>/state                       (CURRENT values, written only by
//                                               `ucache set/unset` — never by hand)
//     < UCACHE_* environment                   (per-invocation override)
// The legacy ~/.config/ucache/config.toml layer is retired.
// The default page size is 4 KiB (a 16 KiB provisional failed the
// read-amplification gate on real NanoAOD traces).
//
// Thread-safety: immutable after construction; safe to share by const ref.
#pragma once

#include "UrlKey.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace ucache {

enum class ValidateMode { kNone, kSize, kSizeMtime, kCksum };
enum class FsyncMode { kOff, kData, kAll };

struct Config {
  std::string cacheDir;                   // UCACHE_DIR / `dir =`; NO default:
                                          // empty => plugin passes through (warn),
                                          // doctor FAILs, CLI commands refuse
  // 4 KiB, and 16 KiB on macOS: Apple silicon writes whole 16 KiB memory
  // pages, so a 4 KiB page written into a hole takes 16 KiB of disk there.
#if defined(__APPLE__)
  static constexpr uint32_t kDefaultPageSize = 16384;
#else
  static constexpr uint32_t kDefaultPageSize = 4096;
#endif
  uint32_t pageSize = kDefaultPageSize;   // UCACHE_PAGE_SIZE, new entries only
  // Growth is bounded by a free-disk FLOOR by default: the cache uses
  // the disk and LRU-evicts to keep `minFreeBytes` free, so an active session
  // fills most of the disk and reclaims under pressure. maxBytes is an OPTIONAL
  // hard cache-size cap for users who want a fixed size instead.
  uint64_t maxBytes = 0;   // UCACHE_MAX_BYTES; optional hard cap. 0 = no byte cap
                           // (default): the free-disk floor governs growth.
  bool budgetAuto = false; // (fromEnv) true iff UCACHE_MAX_BYTES is unset =>
                           // CacheStore auto-sets minFreeBytes from the disk.
  uint64_t minFreeBytes = 0; // UCACHE_MIN_FREE_BYTES; evict (LRU) whenever free
                             // disk drops below this — the default limit and the
                             // accurate cross-process guard (sees the shared dir).
                             // 0 = auto (min(50 GiB, 10% of total), clamped to
                             // <= half of free-at-init) when budgetAuto, else off.
  int evictCheckSeconds = 10; // UCACHE_EVICT_CHECK_S; eviction-check rate limit (0 = always)
  // `in_use_seconds` (UCACHE_IN_USE_S): one window for what readers may still be
  // using. An entry read within it, or whose maps were handed to a reader
  // within it (InUse.h: serving a replica does not move the byte cache's read
  // time), is not an eviction candidate, so a running analysis cannot evict
  // its own working set -- LRU is pessimal for a cyclic scan: with a cache
  // smaller than the set, the victim it picks is exactly the entry wanted
  // next, and the hit rate collapses toward zero instead of the C/W a policy
  // that simply held still would get. Data untouched for longer than this -- an
  // earlier, finished study -- stays the first thing given up, which is the
  // point. When nothing is eligible, growth stops by DECLINING NEW ENTRIES
  // rather than evicting a peer (see CacheStore::admissionBlocked). A map
  // replaced by a newer one keeps its place for the window after it was last
  // used, for a reader that still holds its positions. 0 = no eviction
  // protection (plain LRU), and a replaced map stays valid only while an open
  // handle holds it.
  uint32_t inUseSeconds = 86400;
  double highWater = 0.90;                // UCACHE_HIGH_WATER (fraction of maxBytes)
  double lowWater = 0.75;                 // UCACHE_LOW_WATER
  ValidateMode validate = ValidateMode::kSize; // UCACHE_VALIDATE
  FsyncMode fsync = FsyncMode::kOff;      // UCACHE_FSYNC
  int threads = 0;                        // UCACHE_THREADS; 0 = the CPUs this process may use
  int maxErrors = 5;                      // UCACHE_MAX_ERRORS per handle
  // UCACHE_META_FLUSH_S: the sidecar commit interval, the fill-buffer drain
  // interval, and the period of the plugin's checkpoint that drives both by
  // time and appends a counter line -- so a process that exits without running
  // destructors (a multiprocessing worker) loses at most one period of fill
  // and never its run record.
  int metaFlushSeconds = 30;
  // Fill write buffering: miss-fetched pages stage
  // in RAM and flush as offset-sorted large writes; the buffer also serves
  // reads, so a fill never does random IO against the cache disk. 0 = legacy
  // immediate per-page writes. Crash window = buffered-but-unflushed pages
  // (lost cleanly; publish stays flush-then-bitmap).
  int fillBufferMb = 48;                  // UCACHE_FILL_BUFFER_MB, per entry
  int fillBufferTotalMb = 1024;           // UCACHE_FILL_BUFFER_TOTAL_MB, process-wide
  // Read-ahead for TTree readers (`prefetch`, UCACHE_PREFETCH; OFF by
  // default): the next fill is predicted from the file's own basket map and
  // fetched while the reader computes, into RAM only -- a prefetched page
  // reaches the cache only once the reader has demanded it. The window is one
  // fill's worth per branch, capped per handle; the process-wide cap on staged
  // speculative bytes shrinks the window under pressure. Safety is built in:
  // nothing is fetched until a prediction has been confirmed against a real
  // fill, and a process that finds a quarter of what it read ahead never used
  // switches itself off.
  //
  // OFF because what it returns is worth having but narrow, and it is not
  // free: it is a cold-pass effect (a warm pass has nothing to hide), it is
  // measured at 1.21x on one dataset, one origin and one thread count, it
  // costs about 1% more origin traffic, and it is the newest and largest
  // moving part in the plugin. A user who wants it turns it on; nobody gets
  // it by surprise.
  bool prefetch = false;                  // UCACHE_PREFETCH
  int prefetchWindowMb = 32;              // UCACHE_PREFETCH_WINDOW_MB, per handle
  // Staged speculative bytes plus bytes on the wire, process-wide. It bounds
  // read-ahead's whole RAM footprint, and with 32 readers each holding
  // `prefetch_depth` windows it is what actually sizes the window.
  int prefetchRamMb = 1024;
  // Let a demand read wait for a read-ahead fetch already on the wire for the
  // same bytes instead of sending its own. Off restores the racing behaviour,
  // which costs the bytes twice; kept switchable because a wait is a latency
  // risk where a refetch is only a bandwidth one.
  bool prefetchJoin = true;                // UCACHE_PREFETCH_JOIN
  // How many fills ahead to keep in flight. MEASURED AND LEFT AT ONE: a
  // deeper queue does not make the head of it arrive sooner, because an
  // origin answers one open file's requests one at a time, and predicting
  // further ahead is less accurate -- two fills ahead fetched 6.6% more and
  // dropped 9.7 GB of it unread on a full pass, and the wall rose 6%. Kept
  // as a knob for an origin that overlaps a file's requests.
  int prefetchDepth = 1;                   // UCACHE_PREFETCH_DEPTH
  // Merge predicted ranges separated by less than this into one wire element.
  // A request's cost is dominated by its ELEMENT count, not its bytes -- the
  // origin answers a 16 MB read of 630 scattered pieces in 1.1 s and the same
  // bytes in 4 pieces in 0.06 s -- so bridging a gap can be cheaper than
  // leaving it. The bridged bytes are never staged and never reach the cache;
  // they are transfer padding, paid for in bandwidth. 0 = off.
  int prefetchBridgeKb = 0;                // UCACHE_PREFETCH_BRIDGE_KB
  // Prediction worker threads. One thread cannot both parse a new file's
  // basket map (a quarter second) and keep up with 32 readers' fills.
  int prefetchThreads = 4;                 // UCACHE_PREFETCH_THREADS
  // RAM for parsed basket maps, shared by every prediction thread. One map of
  // a 1500-branch file is about 21 MB, and a map evicted between being parsed
  // and being used is parsed again.
  int prefetchMapCacheMb = 256;            // UCACHE_PREFETCH_MAP_CACHE_MB
  // `revalidate_after` (UCACHE_REVALIDATE_AFTER): cache-freshness window (TTL), a duration with
  // its unit (30m, 12h, 7d, 2w; 0 alone). When a usable local entry was last validated against the
  // origin within it, TRUST it — skip the remote Open+Stat and serve locally (the origin is
  // touched only on a genuine cache miss, fail-open). The same for every URL, a local file's
  // (root://local) included: its file system is asked nothing either. Default 7 days:
  // HEP data is write-once and warm passes that never depend on a flaky/
  // loaded/WAN remote are the founding reliability motivation. Trade-off: a
  // file REPLACED at the origin under the same name serves stale bytes until
  // the window expires (`ucache rm <url>` forces a re-check). 0 = revalidate
  // on every open (the pre-0.9.1 default). `revalidate_seconds` (UCACHE_REVALIDATE_S), the same
  // window in seconds, still works; where both are set, revalidate_after is used.
  int revalidateSeconds = 604800; // the window in effect, in seconds (7 days)
  int revalidateAfter = -1;       // revalidate_after as set, in seconds; -1: not set
  // UCACHE_OPEN_RETRIES (opt-in reliability control):
  // additional attempts after the first for a TRANSIENT open failure (flaky/
  // loaded/WAN remote). 0 = off (default; the Open path is unchanged). Each
  // retry constructs a fresh XrdCl::File (a failed open is terminal on the
  // object) and backs off with full jitter. Read-opens only; write-opens and
  // genuine errors (NotFound/NotAuthorized/...) are never retried. Pairs with
  // UCACHE_REVALIDATE_S: retry rescues the cold fill, revalidate carries warm
  // passes with zero remote contact.
  int openRetries = 0;                    // UCACHE_OPEN_RETRIES
  int openRetryBaseMs = 200;              // UCACHE_OPEN_RETRY_BASE_MS (backoff base)
  int openRetryMaxMs = 5000;              // UCACHE_OPEN_RETRY_MAX_MS (per-attempt cap)
  bool disable = false;                   // UCACHE_DISABLE
  bool transpose = true;                  // `transpose` / UCACHE_TRANSPOSE=0/off/
                                          // false: never serve replica views
                                          // (replica-tier kill switch)
  // `copy_detect` / UCACHE_COPY_DETECT. A handle opened by a copy tool or a
  // copy engine -- xrdcp, xrdfs, xrdadler32, edmCopyUtil, XRootD's copy engine
  // from any language (Python's CopyProcess, gfal2, rucio), gfal2's xrootd
  // plugin, ROOT's static TFile::Cp -- reads straight from the origin, so a
  // copy is the origin's bytes whatever layout the cache would show a reader.
  // off = such handles are ordinary handles and use the cache (`ucache test`
  // turns it off to exercise the byte cache with xrdcp). Fixed at process
  // start, like every setting.
  bool copyDetect = true;                 // UCACHE_COPY_DETECT
  // `max_read_fraction` / UCACHE_MAX_READ_FRACTION, percent, 0..100. A process
  // whose first read of a ROOT file (a TTree or RNTuple of 64 MiB or more)
  // that needs the origin asks for more than this share of the file's data --
  // of the baskets of every branch (pages of every column) covering the same
  // entries -- reads that file straight from the origin and keeps none of its
  // data: a reader that wide would fill the cache with the dataset. Decided
  // once per file per process, at the first request that reads two or more
  // branches. 100 = every file is cached. 0 = every ROOT file with a TTree or
  // RNTuple, of any size, is read straight from the origin (decided once its
  // records are read, whatever the reader asks), and no file gets a new
  // replica (ReadRule.h).
  int maxReadFraction = 25;               // UCACHE_MAX_READ_FRACTION
  // Recompression: ONE switch.
  // `recompress = on` => a file with no replica gets one on its first pass,
  // converted as the job reads it (off by default — opt-in CPU/disk; the user
  // flipping the switch IS the worth-it decision). A file whose layout that
  // pass declines, and data cached earlier that no job reads again, get one
  // only from an explicit `ucache recompress`. `recompress_codecs` = which
  // SOURCE codecs qualify (static fact from basket headers). The default lists
  // the two codecs that
  // are expensive to decode and are what stored physics data actually uses;
  // lz4 and zstd already decode cheaply, so transcoding them to ZSTD-1 would
  // spend disk to buy nothing.
  // The evidence gate (recompress_min_share) is PARKED: .cost/
  // calibration evidence is still collected, but no longer gates builds.
  // Serving already-built replicas is governed by `transpose`, not by these.
  bool recompress = false;                       // UCACHE_RECOMPRESS
  // The original bytes of what was converted -- on a first pass with
  // recompress = on, and by `ucache recompress` -- are NOT kept in the byte
  // cache (the cache would otherwise hold the same data twice). `on` keeps them
  // too, for comparing the two tiers on one cache.
  bool recompressKeepOriginals = false;          // UCACHE_RECOMPRESS_KEEP_ORIGINALS
  // A setting for tests and diagnosis: check what arrives from the origin
  // before it is cached or served (the byte cache's fetches by the key position
  // of each basket); a block that fails is never kept or served, the read fails
  // with an error naming the copy and the reason, and the failure is reported.
  // Forced on by `failover` for each file failover applies to, not here
  // (HandleState::federation; checksOrigin in the plugin).
  // `recompress = on` does not force it: recompression checks every block it
  // converts by the block's own checksum whatever this says.
  bool checkOriginIntegrity = false;             // UCACHE_CHECK_ORIGIN_INTEGRITY
  // `failover`, on by default: decided for each file at its open. It applies to
  // a file whose URL names a server that reports a manager role (a redirector:
  // asked once per server and process, ServerRole.h), or whose URL carries a
  // host pattern in `tried=`; any other file is read as with it off, as 1.4.0
  // read every file. The XRootD client's connection settings, which are the
  // process's, are never changed; check_origin_integrity is forced for the
  // files failover applies to. `off` reads every file as 1.4.0 did.
  bool failover = true; // UCACHE_FAILOVER
  // A value of failover that is none of on/off (or 1/0/true/false), and where it was
  // found ("env says 'maybe'"); empty when none. It was ignored; `doctor` reports it.
  std::string badFailover;
  // `logical_name_prefixes` (no environment variable: it is a property of the
  // cache, and two processes keying one URL two ways would make two entries of
  // one file): a space-separated list, "off" by default (keys by URL). Set, a URL
  // whose normalized path holds one of them is keyed by its logical name,
  // "lfn:/store/...", so one file reached through any site or redirector is one
  // cache entry: the name is the entry, each URL that reached it an alias.
  // The assumption it makes: a path that holds one names the same unchanging
  // bytes on every server. Independent of failover. A list
  // that is not valid is warned about once, keys stay by URL, and `doctor`
  // fails. Held normalized (normalizedPrefixes) once loaded. See UrlKey.h
  // KeyRules for how the name is taken from the path.
  std::string logicalNamePrefixes = kDefaultLogicalNamePrefixes;
  // The entry the file read through `url` is held in (EntryNames.h): `keys.key(url)` resolved
  // through the cache's names, so every name of one entry (its logical name, each URL that reached
  // it) gives that entry. nullopt for a URL that is not one. Blocks on small local file reads.
  std::optional<UrlKey> entryKey(const std::string& url) const;
  // `mixed_maps`: a TTree file with a slot store is shown, at each open, the
  // newest MIXED map -- the baskets converted by then stated at their real
  // length, the rest at their slot's -- so a later pass reads what the store
  // holds and no padding. off = every open is shown the slot layout alone,
  // every basket at its slot's length: the same address space on every machine
  // with the same settings, for readers that hand basket positions to workers
  // on other machines with caches of their own (uproot.dask with remote
  // workers).
  bool mixedMaps = true;                         // UCACHE_MIXED_MAPS
  // `replica_direct_io`: reads of the replicas' slot stores bypass the page cache (O_DIRECT on
  // Linux, F_NOCACHE on macOS) into a buffer of uCache's own, from which each record is copied to
  // the reader and checked in one pass. For replicas larger than memory, which fill the page cache
  // on every pass and have it reclaimed again; off (the default) where they fit, so that a warm
  // pass reads them from memory. A file system that refuses direct I/O is read as before.
  bool replicaDirectIo = false; // UCACHE_REPLICA_DIRECT_IO
  // `complete_chunks`: when a read fetches baskets of a TTree branch, that branch's other baskets
  // in the same clusters (the chunks of entries ROOT's read cache reads together) are fetched too,
  // so that a later pass, whose read cache may read a cluster's baskets ahead in another layout (a
  // map), finds them in the cache: converted in a file with a replica store (ColdRun.cc), kept in
  // the byte cache otherwise, for branches in a codec of recompress_codecs (ChunkComplete.h). off =
  // only the baskets the reader asks for.
  bool completeChunks = true;                                // UCACHE_COMPLETE_CHUNKS
  std::vector<std::string> recompressCodecs{"lzma", "zlib"}; // UCACHE_RECOMPRESS_CODECS
  // `trace = io` writes a sampled per-operation JSON trace
  // next to the process's stats file; `trace_sample = N` records every Nth
  // read-class op (1 = everything). Off ("") by default — zero cost.
  std::string trace;    // UCACHE_TRACE ("io" | "off"/"")
  int traceSample = 64; // UCACHE_TRACE_SAMPLE
  std::vector<std::string> keepCgi;       // UCACHE_KEEP_CGI comma list
  // The rules every caller keys a file by (keep_cgi, and with logical_name_prefixes set the
  // logical names), built from the fields above once every layer is applied.
  KeyRules keys;
  std::vector<std::string> allowHosts;    // UCACHE_ALLOW glob list (empty = all)
  std::vector<std::string> denyHosts;     // UCACHE_DENY glob list

  // `announce` / UCACHE_ANNOUNCE=0/off/false. An XRootD server learns who is
  // talking to it from an application name and an information string the
  // client sends at login; by default they name the host program, so a cache
  // in front of it cannot be told apart from the program reading directly.
  // uCache names itself there instead and keeps the host program beside it
  // (see the plugin's announcement header). Sites can then see how much of
  // their traffic comes through a cache, which is the whole point. Off = say
  // nothing, i.e. the host program's own name as before. A name exported in
  // the environment always wins over both settings. Nothing is announced when
  // uCache is not in the data path (`disable`, or no cache dir): the requests
  // the server sees are then the program's own.
  bool announce = true;

  // Per-key provenance for `ucache settings` / doctor: "conf", "state" or
  // "env" for keys that were explicitly set; absent = built-in default.
  std::map<std::string, std::string> sources;

  // Loads the full stack: defaults -> plugin conf -> <cacheDir>/state -> env.
  static Config fromEnv();
  // As above, with the plugin conf supplied as the key/value map XrdCl hands
  // to XrdClGetPlugIn (url/lib/enable are XrdCl's and ignored here).
  static Config fromEnv(const std::map<std::string, std::string>* pluginConf);
  // As above, with the plugin conf read from a file (CLI: the same conf file
  // XrdCl would process, discovered via the standard search order).
  static Config fromEnv(const std::string& pluginConfPath);

  // The settings vocabulary: canonical key name + its UCACHE_* env twin (null
  // for a key the environment cannot set: logical_name_prefixes).
  struct KeyInfo {
    const char* key;
    const char* envName;
  };
  static const std::vector<KeyInfo>& knownKeys();
  // Settings that no longer exist, kept so that one still set somewhere is
  // named with the reason instead of being reported as a typo. `key` is null
  // for an environment-only name, `envName` null for a file-only key. Every
  // layer consults the same table: the conf and state files and `ucache set`
  // by key, the environment by name (warned once per process).
  struct RetiredKey {
    const char* key;
    const char* envName;
    const char* reason;
  };
  static const std::vector<RetiredKey>& retiredKeys();
  // The reason a key or environment name was retired, or null if it was not.
  static const char* retiredReason(const std::string& keyOrEnv);
  // Keys `ucache set` may write into the state file: any known key except
  // `dir` (the state file lives INSIDE the cache dir — bootstrap order).
  static bool stateSettable(const std::string& key);
  // What `ucache set <key> <value>` adds below its confirmation, given the
  // settings in force before it ("" = nothing to add): a value another setting
  // overrides, or what a switch changes beyond its own name.
  std::string setNote(const std::string& key, const std::string& value) const;
  // The freshness check an entry of `key` gets: `validate`, except that an
  // entry keyed by logical name is checked on its size where validate =
  // size+mtime (a modification time belongs to one site's copy, and would
  // start the entry again at every change of site), and that a local file
  // (root://local, UrlKey.h) not keyed by a logical name is checked on its size
  // and modification time unless validate = none: a file rewritten in place
  // must not be served from the bytes it had before.
  ValidateMode validateFor(const UrlKey& key) const {
    if (key.logical())
      return validate == ValidateMode::kSizeMtime ? ValidateMode::kSize : validate;
    if (key.host == kLocalFileHost && validate != ValidateMode::kNone)
      return ValidateMode::kSizeMtime;
    return validate;
  }
  // Serialized current value of a known key (for `ucache settings`).
  std::string valueOf(const std::string& key) const;
  // The CLI-managed current-values file.
  static std::string statePath(const std::string& cacheDir) { return cacheDir + "/state"; }

  // A duration with its unit, as revalidate_after takes it: digits then s, m, h, d or w (`0` alone
  // needs none), at most 2^31 - 1 seconds. False (`seconds` untouched) for anything else, a bare
  // number among them.
  static bool parseDuration(const std::string& v, uint64_t& seconds);
  // `seconds` in the largest of d, h, m, s that writes it whole (604800 -> "7d"; 0 -> "0").
  static std::string formatDuration(uint64_t seconds);

  // page size must be a power of two in [4 KiB, 1 MiB].
  static bool validPageSize(uint32_t p) {
    return p >= 4096 && p <= (1u << 20) && (p & (p - 1)) == 0;
  }
};

} // namespace ucache
