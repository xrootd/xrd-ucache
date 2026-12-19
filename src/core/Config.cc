#include "Config.h"

#include "EntryNames.h"

#include "Log.h"

#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <cctype>
#include <mutex>
#include <set>
#include <sstream>

namespace ucache {
namespace {

const char* env(const char* name) { return ::getenv(name); }

std::vector<std::string> splitCommas(const std::string& s) {
  std::vector<std::string> out;
  std::istringstream in(s);
  std::string item;
  while (std::getline(in, item, ','))
    if (!item.empty())
      out.push_back(item);
  return out;
}

std::string trim(const std::string& s) {
  size_t a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos)
    return "";
  return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

std::string unquote(const std::string& s) {
  if (s.size() >= 2 && (s.front() == '"' || s.front() == '\'') && s.back() == s.front())
    return s.substr(1, s.size() - 2);
  return s;
}

// Cut a config line at the first '#' that is OUTSIDE quotes, so a '#' inside a
// value (e.g. a path "/data/run#42") is preserved rather than truncated.
std::string stripComment(const std::string& line) {
  char q = 0;
  for (size_t i = 0; i < line.size(); ++i) {
    char c = line[i];
    if (q) {
      if (c == q)
        q = 0;
    } else if (c == '"' || c == '\'') {
      q = c;
    } else if (c == '#') {
      return line.substr(0, i);
    }
  }
  return line;
}

// Parse a byte size with optional k/m/g/t suffix (like page_size). Returns false
// (leaving out untouched) on garbage — so a typo can't silently reinterpret the
// value or disable the auto disk-floor.
bool parseBytes(const char* v, uint64_t& out) {
  if (!v || *v < '0' || *v > '9')
    return false; // no leading digit
  char* end = nullptr;
  uint64_t n = ::strtoull(v, &end, 10);
  uint64_t mult = 1;
  switch (end && *end ? *end : '\0') {
    case 'k': case 'K': mult = 1ull << 10; break;
    case 'm': case 'M': mult = 1ull << 20; break;
    case 'g': case 'G': mult = 1ull << 30; break;
    case 't': case 'T': mult = 1ull << 40; break;
    default: break;
  }
  out = n * mult;
  return true;
}

// Shared value interpreters so every layer (conf, state, env) agrees exactly.
void setPageSize(Config& c, const char* v) {
  uint32_t p = static_cast<uint32_t>(::strtoul(v, nullptr, 10));
  if (const char* s = v + ::strspn(v, "0123456789"); *s == 'k' || *s == 'K')
    p *= 1024;
  else if (*s == 'm' || *s == 'M')
    p *= 1024 * 1024;
  if (Config::validPageSize(p))
    c.pageSize = p;
  else
    UCACHE_WARN("page_size=%s invalid (need pow2 in [4KiB,1MiB]); using %u", v, c.pageSize);
}
void setValidate(Config& c, const std::string& s) {
  if (s == "none")
    c.validate = ValidateMode::kNone;
  else if (s == "size")
    c.validate = ValidateMode::kSize;
  else if (s == "size+mtime")
    c.validate = ValidateMode::kSizeMtime;
  else if (s == "cksum")
    c.validate = ValidateMode::kCksum;
  else
    UCACHE_WARN("validate=%s unknown; using 'size'", s.c_str());
}
void setFsync(Config& c, const std::string& s) {
  if (s == "off")
    c.fsync = FsyncMode::kOff;
  else if (s == "data")
    c.fsync = FsyncMode::kData;
  else if (s == "all")
    c.fsync = FsyncMode::kAll;
  else
    UCACHE_WARN("fsync=%s unknown; using 'off'", s.c_str());
}
bool truthy(const std::string& v) { return v == "1" || v == "true" || v == "on"; }
bool falsy(const std::string& v) { return v == "0" || v == "off" || v == "false"; }

// Apply one settings key (shared by the plugin conf, the state file and the
// env layer — every layer parses identically). `src` labels warnings;
// `pluginConf` additionally accepts XrdCl's own keys (url/lib/enable) as
// silent no-ops. Sets explicitMax when a positive byte cap is given, so
// budgetAuto is not turned back on. Returns true iff the key is a recognized
// ucache setting (callers record provenance on true).
bool applyKey(Config& c, const std::string& k, const std::string& v, bool& explicitMax,
              const char* src, bool pluginConf) {
  if (k == "dir")
    c.cacheDir = v;
  else if (k == "page_size")
    setPageSize(c, v.c_str());
  else if (k == "max_bytes") {
    uint64_t mb;
    if (parseBytes(v.c_str(), mb)) {
      c.maxBytes = mb;
      if (mb > 0)
        explicitMax = true; // explicit 0 => no byte cap; auto floor still governs
    } else
      UCACHE_WARN("%s: max_bytes=%s invalid; ignored", src, v.c_str());
  } else if (k == "min_free_bytes") {
    if (!parseBytes(v.c_str(), c.minFreeBytes))
      UCACHE_WARN("%s: min_free_bytes=%s invalid; ignored", src, v.c_str());
  } else if (k == "disable")
    c.disable = truthy(v);
  else if (k == "high_water")
    c.highWater = ::atof(v.c_str());
  else if (k == "low_water")
    c.lowWater = ::atof(v.c_str());
  else if (k == "evict_check_seconds")
    c.evictCheckSeconds = ::atoi(v.c_str());
  else if (k == "in_use_seconds") {
    char* end = nullptr;
    const long long n = std::strtoll(v.c_str(), &end, 10);
    if (!v.empty() && end && *end == '\0' && n >= 0 && n <= UINT32_MAX) {
      c.inUseSeconds = static_cast<uint32_t>(n);
    } else {
      UCACHE_WARN("%s: in_use_seconds=%s invalid (seconds, 0 or more); ignored", src, v.c_str());
      return false;
    }
  }
  else if (k == "validate")
    setValidate(c, v);
  else if (k == "fsync")
    setFsync(c, v);
  else if (k == "threads")
    c.threads = ::atoi(v.c_str());
  else if (k == "max_errors")
    c.maxErrors = ::atoi(v.c_str());
  else if (k == "meta_flush_seconds")
    c.metaFlushSeconds = ::atoi(v.c_str());
  else if (k == "fill_buffer_mb")
    c.fillBufferMb = ::atoi(v.c_str());
  else if (k == "fill_buffer_total_mb")
    c.fillBufferTotalMb = ::atoi(v.c_str());
  else if (k == "prefetch")
    c.prefetch = !falsy(v); // default on; see Config.h
  else if (k == "prefetch_window_mb")
    c.prefetchWindowMb = ::atoi(v.c_str());
  else if (k == "prefetch_join")
    c.prefetchJoin = !falsy(v);
  else if (k == "prefetch_ram_mb")
    c.prefetchRamMb = ::atoi(v.c_str());
  else if (k == "prefetch_depth")
    c.prefetchDepth = ::atoi(v.c_str());
  else if (k == "prefetch_bridge_kb")
    c.prefetchBridgeKb = ::atoi(v.c_str());
  else if (k == "prefetch_threads")
    c.prefetchThreads = ::atoi(v.c_str());
  else if (k == "prefetch_map_cache_mb")
    c.prefetchMapCacheMb = ::atoi(v.c_str());
  else if (k == "revalidate_seconds")
    c.revalidateSeconds = ::atoi(v.c_str());
  else if (k == "revalidate_after") {
    uint64_t s = 0;
    if (!Config::parseDuration(v, s)) {
      UCACHE_WARN("%s: revalidate_after=%s invalid (a duration with its unit: 30m, 12h, 7d, 2w; "
                  "or 0); ignored",
                  src, v.c_str());
      return false;
    }
    c.revalidateAfter = static_cast<int>(s);
  } else if (k == "open_retries")
    c.openRetries = ::atoi(v.c_str());
  else if (k == "open_retry_base_ms")
    c.openRetryBaseMs = ::atoi(v.c_str());
  else if (k == "open_retry_max_ms")
    c.openRetryMaxMs = ::atoi(v.c_str());
  else if (k == "transpose")
    c.transpose = !falsy(v); // replica-tier kill switch
  else if (k == "announce")
    c.announce = !falsy(v); // default on; see Config.h
  else if (k == "copy_detect")
    c.copyDetect = !falsy(v); // default on; see Config.h
  else if (k == "max_read_fraction") {
    // 1..100 read as before (a leading number); 0 only as a plain zero, so that a value that is
    // not a number (which reads as 0) is still refused rather than taken for 0.
    const int pct = ::atoi(v.c_str());
    const bool zero = !v.empty() && v.find_first_not_of('0') == std::string::npos;
    if ((pct >= 1 && pct <= 100) || zero) {
      c.maxReadFraction = zero ? 0 : pct;
    } else {
      UCACHE_WARN("%s: max_read_fraction=%s invalid (a percentage, 0 to 100); ignored", src,
                  v.c_str());
      return false; // the layer below still governs, and `settings` must say so
    }
  }
  else if (k == "recompress")
    c.recompress = truthy(v);
  else if (k == "recompress_keep_originals")
    c.recompressKeepOriginals = truthy(v);
  else if (k == "check_origin_integrity")
    c.checkOriginIntegrity = truthy(v);
  else if (k == "failover") {
    // on or off, in any case (and the words the other switches take: 1/true, 0/false). Any other
    // value is refused: the layer below governs (the default, on, when none sets it), and `doctor`
    // names the value.
    std::string lv = v;
    for (char& ch : lv)
      ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (truthy(lv)) {
      c.failover = true;
    } else if (falsy(lv)) {
      c.failover = false;
    } else {
      c.badFailover = std::string(src) + " says '" + v + "'";
      static auto* mu = new std::mutex;
      static auto* warned = new std::set<std::string>;
      std::lock_guard<std::mutex> g(*mu);
      if (warned->insert(c.badFailover).second)
        UCACHE_WARN("%s: failover=%s invalid (on or off); ignored", src, v.c_str());
      return false; // the layer below still governs, and `settings` must say so
    }
  }
  else if (k == "logical_name_prefixes")
    c.logicalNamePrefixes = falsy(v) ? std::string("off") : v; // checked once, at the end
  else if (k == "mixed_maps")
    c.mixedMaps = !falsy(v); // default on; see Config.h
  else if (k == "replica_direct_io")
    c.replicaDirectIo = truthy(v);
  else if (k == "complete_chunks")
    c.completeChunks = !falsy(v); // default on; see Config.h
  else if (k == "recompress_codecs")
    c.recompressCodecs = splitCommas(v);
  else if (k == "trace") {
    if (v == "io")
      c.trace = "io";
    else if (v == "off" || falsy(v))
      c.trace.clear();
    else {
      UCACHE_WARN("%s: trace '%s' unknown (io|off); ignored", src, v.c_str());
      return false;
    }
  } else if (k == "trace_sample")
    c.traceSample = ::atoi(v.c_str());
  else if (k == "keep_cgi")
    c.keepCgi = splitCommas(v);
  else if (k == "allow")
    c.allowHosts = splitCommas(v);
  else if (k == "deny")
    c.denyHosts = splitCommas(v);
  else if (k == "log")
    Log::configure(v.c_str());
  else if (pluginConf && (k == "url" || k == "lib" || k == "enable"))
    return false; // XrdCl's own plugin keys — not ours, no warning
  else if (const char* why = Config::retiredReason(k)) {
    // Named, not "unknown": the user set it on purpose once, and deserves to
    // hear why it stopped doing anything. No source is recorded.
    const std::string remedy = std::strcmp(src, "state") == 0
                                   ? "`ucache unset " + k + "` removes it"
                                   : std::string("delete it from the file");
    UCACHE_WARN("%s: '%s' is no longer a setting: it %s; ignored — %s", src, k.c_str(), why,
                remedy.c_str());
    return false;
  } else {
    UCACHE_WARN("%s: unknown key '%s' ignored", src, k.c_str());
    return false;
  }
  return true;
}

// Minimal flat `key = value` file: `#` comments, optional quotes;
// no sections/arrays. Absent file = no-op. Parses the XrdCl plugin conf
// (tag "conf", pluginConf=true) and the CLI-managed state file (tag "state",
// where `dir` is refused — the state file lives inside the cache dir, so it
// cannot relocate it).
void loadKeyValueFile(Config& c, const std::string& path, bool& explicitMax, const char* tag) {
  std::ifstream in(path);
  if (!in)
    return;
  const bool pluginConf = ::strcmp(tag, "conf") == 0;
  const char* src = pluginConf ? "ucache.conf" : tag;
  std::string line;
  while (std::getline(in, line)) {
    line = stripComment(line);
    auto eq = line.find('=');
    if (eq == std::string::npos)
      continue;
    std::string k = trim(line.substr(0, eq));
    std::string v = unquote(trim(line.substr(eq + 1)));
    if (k.empty() || v.empty())
      continue;
    if (!pluginConf && k == "dir") {
      UCACHE_WARN("state: 'dir' cannot be set in the state file; ignored");
      continue;
    }
    if (applyKey(c, k, v, explicitMax, src, pluginConf))
      c.sources[k] = tag;
  }
}

// Env layer (highest): every UCACHE_* twin routes through the SAME applyKey
// as the files, so a value means the same thing wherever it is set.
void applyEnvLayer(Config& c, bool& explicitMax) {
  for (const auto& spec : Config::knownKeys()) {
    if (!spec.envName) // a property of the cache: no environment variable sets it
      continue;
    const char* v = env(spec.envName);
    if (!v || !*v) // empty = unset (keep the file/state value)
      continue;
    if (applyKey(c, spec.key, v, explicitMax, spec.envName, /*pluginConf=*/false))
      c.sources[spec.key] = "env";
  }
  // A retired name is never applied, and the loop above passes over it in
  // silence (it visits only the live vocabulary). Say so once per process: the
  // settings are loaded again by some commands, and a job's log should carry
  // the line once, not once per load. After the loop, so that UCACHE_LOG
  // governs these lines too. Leaked, like the plugin's other statics: config
  // can be loaded while the process is exiting.
  static auto* mu = new std::mutex;
  static auto* warned = new std::set<std::string>;
  for (const auto& r : Config::retiredKeys()) {
    const char* v = r.envName ? env(r.envName) : nullptr;
    if (!v || !*v)
      continue;
    std::lock_guard<std::mutex> g(*mu);
    if (warned->insert(r.envName).second)
      UCACHE_WARN("%s is no longer used: it %s; ignored — unset it", r.envName, r.reason);
  }
}

// Final validation + derived flags, applied once after all layers.
void clampAndFinish(Config& c, bool explicitMax) {
  if (c.revalidateAfter >= 0) // the window's own name wins over the one in seconds
    c.revalidateSeconds = c.revalidateAfter;
  if (c.evictCheckSeconds < 0)
    c.evictCheckSeconds = 10;
  if (c.lowWater <= 0 || c.highWater > 1.0 || c.lowWater >= c.highWater) {
    UCACHE_WARN("invalid watermarks (%.2f/%.2f); using 0.90/0.75", c.highWater, c.lowWater);
    c.highWater = 0.90;
    c.lowWater = 0.75;
  }
  // budgetAuto iff NO explicit (positive) byte cap from any layer: resolve a
  // free-disk floor in CacheStore.
  c.budgetAuto = !explicitMax;
  // Recompression checks every block it converts by the block's own checksum
  // whatever this setting says (ColdRun.cc), so it does not force it.
  // Reading from more than one copy is safe only when what arrives is checked:
  // a copy that differs from the file's own checksums is caught before it is
  // kept or served. Failover forces it for each file it applies to, at the file's
  // open (the plugin's checksOrigin), so the setting itself is left as it is here.
  // The key rules, from the final values. Logical names whenever
  // logical_name_prefixes is set, whatever failover says; a list that
  // is not valid leaves keys by URL, warned once per process (the settings are
  // loaded more than once).
  c.keys = KeyRules(c.keepCgi, /*logical=*/true, c.logicalNamePrefixes);
  if (c.keys.prefixesValid()) {
    c.logicalNamePrefixes = normalizedPrefixes(c.logicalNamePrefixes);
  } else {
    static auto* mu = new std::mutex;
    static auto* warned = new std::set<std::string>;
    std::lock_guard<std::mutex> g(*mu);
    if (warned->insert(c.logicalNamePrefixes).second)
      UCACHE_WARN("logical_name_prefixes '%s' is not valid (%s); files are keyed by their URL — "
                  "`ucache doctor` fails until it is fixed",
                  c.logicalNamePrefixes.c_str(), c.keys.prefixesError().c_str());
  }
}

// Layers above the conf: state file (found under the EFFECTIVE cache dir —
// env UCACHE_DIR wins over the conf for locating it, matching the final
// precedence; no dir anywhere => no state layer), then env.
void finishLoad(Config& c, bool& explicitMax) {
  std::string dir = c.cacheDir;
  if (const char* v = env("UCACHE_DIR"); v && *v)
    dir = v;
  if (!dir.empty())
    loadKeyValueFile(c, Config::statePath(dir), explicitMax, "state");
  applyEnvLayer(c, explicitMax);
  clampAndFinish(c, explicitMax);
}

} // namespace

Config Config::fromEnv() {
  return fromEnv(static_cast<const std::map<std::string, std::string>*>(nullptr));
}

Config Config::fromEnv(const std::string& pluginConfPath) {
  Config c;
  bool explicitMax = false;
  if (!pluginConfPath.empty())
    loadKeyValueFile(c, pluginConfPath, explicitMax, "conf");
  finishLoad(c, explicitMax);
  return c;
}

Config Config::fromEnv(const std::map<std::string, std::string>* pluginConf) {
  Config c;
  bool explicitMax = false;

  // The XrdCl plugin conf — the single user-facing DEFAULTS file.
  // XrdCl hands the conf's key/value map to XrdClGetPlugIn; url/lib/enable
  // are XrdCl's own keys.
  if (pluginConf)
    for (const auto& [k, v] : *pluginConf) {
      if (k.empty() || v.empty())
        continue;
      if (applyKey(c, k, v, explicitMax, "ucache.conf", /*pluginConf=*/true))
        c.sources[k] = "conf";
    }

  finishLoad(c, explicitMax);
  return c;
}

bool Config::parseDuration(const std::string& v, uint64_t& seconds) {
  if (v == "0") {
    seconds = 0;
    return true;
  }
  size_t i = 0;
  uint64_t n = 0;
  while (i < v.size() && v[i] >= '0' && v[i] <= '9' && n <= (1ull << 40))
    n = n * 10 + static_cast<uint64_t>(v[i++] - '0');
  if (i == 0 || i + 1 != v.size())
    return false; // no digits, no unit, or more after it
  uint64_t unit = 0;
  switch (v[i]) {
  case 's':
    unit = 1;
    break;
  case 'm':
    unit = 60;
    break;
  case 'h':
    unit = 3600;
    break;
  case 'd':
    unit = 86400;
    break;
  case 'w':
    unit = 604800;
    break;
  default:
    return false;
  }
  if (n > static_cast<uint64_t>(INT_MAX) / unit)
    return false;
  seconds = n * unit;
  return true;
}

std::string Config::formatDuration(uint64_t seconds) {
  if (seconds == 0)
    return "0";
  if (seconds % 86400 == 0)
    return std::to_string(seconds / 86400) + "d";
  if (seconds % 3600 == 0)
    return std::to_string(seconds / 3600) + "h";
  if (seconds % 60 == 0)
    return std::to_string(seconds / 60) + "m";
  return std::to_string(seconds) + "s";
}

const std::vector<Config::KeyInfo>& Config::knownKeys() {
  static const std::vector<KeyInfo> kKeys = {
      {"dir", "UCACHE_DIR"},
      {"page_size", "UCACHE_PAGE_SIZE"},
      {"max_bytes", "UCACHE_MAX_BYTES"},
      {"min_free_bytes", "UCACHE_MIN_FREE_BYTES"},
      {"evict_check_seconds", "UCACHE_EVICT_CHECK_S"},
      {"in_use_seconds", "UCACHE_IN_USE_S"},
      {"high_water", "UCACHE_HIGH_WATER"},
      {"low_water", "UCACHE_LOW_WATER"},
      {"validate", "UCACHE_VALIDATE"},
      {"fsync", "UCACHE_FSYNC"},
      {"threads", "UCACHE_THREADS"},
      {"max_errors", "UCACHE_MAX_ERRORS"},
      {"meta_flush_seconds", "UCACHE_META_FLUSH_S"},
      {"fill_buffer_mb", "UCACHE_FILL_BUFFER_MB"},
      {"fill_buffer_total_mb", "UCACHE_FILL_BUFFER_TOTAL_MB"},
      {"prefetch", "UCACHE_PREFETCH"},
      {"prefetch_window_mb", "UCACHE_PREFETCH_WINDOW_MB"},
      {"prefetch_ram_mb", "UCACHE_PREFETCH_RAM_MB"},
      {"prefetch_join", "UCACHE_PREFETCH_JOIN"},
      {"prefetch_depth", "UCACHE_PREFETCH_DEPTH"},
      {"prefetch_bridge_kb", "UCACHE_PREFETCH_BRIDGE_KB"},
      {"prefetch_threads", "UCACHE_PREFETCH_THREADS"},
      {"prefetch_map_cache_mb", "UCACHE_PREFETCH_MAP_CACHE_MB"},
      {"revalidate_seconds", "UCACHE_REVALIDATE_S"},
      {"revalidate_after", "UCACHE_REVALIDATE_AFTER"},
      {"open_retries", "UCACHE_OPEN_RETRIES"},
      {"open_retry_base_ms", "UCACHE_OPEN_RETRY_BASE_MS"},
      {"open_retry_max_ms", "UCACHE_OPEN_RETRY_MAX_MS"},
      {"disable", "UCACHE_DISABLE"},
      {"transpose", "UCACHE_TRANSPOSE"},
      {"announce", "UCACHE_ANNOUNCE"},
      {"copy_detect", "UCACHE_COPY_DETECT"},
      {"max_read_fraction", "UCACHE_MAX_READ_FRACTION"},
      {"recompress", "UCACHE_RECOMPRESS"},
      {"recompress_keep_originals", "UCACHE_RECOMPRESS_KEEP_ORIGINALS"},
      {"check_origin_integrity", "UCACHE_CHECK_ORIGIN_INTEGRITY"},
      {"failover", "UCACHE_FAILOVER"},
      {"logical_name_prefixes", nullptr},
      {"mixed_maps", "UCACHE_MIXED_MAPS"},
      {"replica_direct_io", "UCACHE_REPLICA_DIRECT_IO"},
      {"complete_chunks", "UCACHE_COMPLETE_CHUNKS"},
      {"recompress_codecs", "UCACHE_RECOMPRESS_CODECS"},
      {"trace", "UCACHE_TRACE"},
      {"trace_sample", "UCACHE_TRACE_SAMPLE"},
      {"keep_cgi", "UCACHE_KEEP_CGI"},
      {"allow", "UCACHE_ALLOW"},
      {"deny", "UCACHE_DENY"},
      {"log", "UCACHE_LOG"},
  };
  return kKeys;
}

const std::vector<Config::RetiredKey>& Config::retiredKeys() {
  static const std::vector<RetiredKey> kRetired = {
      {"evict_protect_seconds", "UCACHE_EVICT_PROTECT_S",
       "is now `in_use_seconds`: one window for how long after a reader last used a file it "
       "stays protected from eviction and its replaced maps stay valid"},
      {"map_expiry_seconds", "UCACHE_MAP_EXPIRY_S",
       "is now `in_use_seconds`: one window for how long after a reader last used a file it "
       "stays protected from eviction and its replaced maps stay valid"},
      {"recompress_drain_jobs", "UCACHE_RECOMPRESS_DRAIN_JOBS",
       "sized the background recompression worker, which no longer exists (a file's replica is "
       "created as a job first reads it, and `ucache recompress` builds what is already cached)"},
      {"recompress_reclaim", "UCACHE_RECOMPRESS_RECLAIM",
       "chose what the byte cache freed once a file had a replica; now the originals are freed as "
       "they are converted (unless `recompress_keep_originals = on`), and a basket or page kept "
       "as stored always stays, since it is the only copy"},
      {nullptr, "UCACHE_RECOMPRESS_HELPER",
       "named the program the background recompression worker ran as, and that worker no longer "
       "exists (a file's replica is created as a job first reads it, and `ucache recompress` "
       "builds what is already cached)"},
  };
  return kRetired;
}

const char* Config::retiredReason(const std::string& keyOrEnv) {
  for (const auto& r : retiredKeys())
    if ((r.key && keyOrEnv == r.key) || (r.envName && keyOrEnv == r.envName))
      return r.reason;
  return nullptr;
}

bool Config::stateSettable(const std::string& key) {
  if (key == "dir")
    return false; // the state file lives inside the cache dir
  for (const auto& spec : knownKeys())
    if (key == spec.key)
      return true;
  return false;
}

std::string Config::setNote(const std::string& key, const std::string& value) const {
  if (key == "check_origin_integrity" && falsy(value) && failover)
    return "  the check stays on for the files failover applies to (those whose URL names a "
           "redirector, or carries a host pattern in tried=): failover forces it on for them";
  std::string lv = value; // failover takes its words in any case
  for (char& ch : lv)
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  if (key == "failover" && falsy(lv))
    return "  every file is read as in uCache 1.4.0: no open or read is made again at another "
           "copy, and check_origin_integrity is not forced on";
  if (key == "failover" && truthy(lv))
    return "  each file is decided at its open: the server its URL names is asked once per job what "
           "it is (its login flags and, for one that says manager there, its configured role, as "
           "`xrdfs <host> query config role` shows it; at most 5 s in all); a redirector (a manager, "
           "a meta manager or a supervisor, a site's own redirector included) has failover for the "
           "files opened there: an open or read that fails at one copy is made again at another, "
           "copies are checked, and check_origin_integrity is forced for them; a file at any other "
           "server (a data server, an EOS instance, whose role is none), or one that does not "
           "answer in time, has nothing to fail over to and is read as with failover off (a URL "
           "whose tried= carries a host pattern, such as tried=*.example.org, has failover "
           "wherever it points). The XRootD client's connection settings are left as they are";
  if (key == "max_read_fraction" && !value.empty() &&
      value.find_first_not_of('0') == std::string::npos)
    return "  every ROOT file with a TTree or RNTuple is read straight from the origin and the "
           "data of its main tree or RNTuple is not cached (its records and its other trees are); "
           "bytes cached earlier are still served, and other files are cached as usual";
  if (key == "logical_name_prefixes")
    return normalizedPrefixes(value) != "off" && logicalNamePrefixesValid(value)
               ? "  a file whose path holds one of these prefixes is cached under its logical name: "
                 "the entries already cached keep their data and take the name (nothing is "
                 "fetched again or copied), and every URL of a file reaches its entry once its "
                 "copy is found that entry's size"
               : "  files are keyed by their URL";
  return "";
}

std::optional<UrlKey> Config::entryKey(const std::string& url) const {
  auto k = keys.key(url);
  if (!k)
    return k;
  return resolveEntry(*k, cacheDir);
}

std::string Config::valueOf(const std::string& key) const {
  auto onoff = [](bool x) { return std::string(x ? "on" : "off"); };
  auto join = [](const std::vector<std::string>& v) {
    std::string s;
    for (const auto& e : v) {
      if (!s.empty())
        s += ",";
      s += e;
    }
    return s.empty() ? std::string("-") : s;
  };
  if (key == "dir")
    return cacheDir.empty() ? "(unset)" : cacheDir;
  if (key == "page_size")
    return std::to_string(pageSize);
  if (key == "max_bytes")
    return std::to_string(maxBytes);
  if (key == "min_free_bytes")
    return minFreeBytes ? std::to_string(minFreeBytes) : std::string(budgetAuto ? "0 (auto)" : "0");
  if (key == "evict_check_seconds")
    return std::to_string(evictCheckSeconds);
  if (key == "in_use_seconds")
    return std::to_string(inUseSeconds);
  if (key == "high_water" || key == "low_water") {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.2f", key == "high_water" ? highWater : lowWater);
    return buf;
  }
  if (key == "validate")
    switch (validate) {
      case ValidateMode::kNone: return "none";
      case ValidateMode::kSize: return "size";
      case ValidateMode::kSizeMtime: return "size+mtime";
      case ValidateMode::kCksum: return "cksum";
    }
  if (key == "fsync")
    switch (fsync) {
      case FsyncMode::kOff: return "off";
      case FsyncMode::kData: return "data";
      case FsyncMode::kAll: return "all";
    }
  if (key == "threads")
    return std::to_string(threads);
  if (key == "max_errors")
    return std::to_string(maxErrors);
  if (key == "fill_buffer_mb")
    return std::to_string(fillBufferMb);
  if (key == "fill_buffer_total_mb")
    return std::to_string(fillBufferTotalMb);
  if (key == "prefetch")
    return onoff(prefetch);
  if (key == "prefetch_window_mb")
    return std::to_string(prefetchWindowMb);
  if (key == "prefetch_ram_mb")
    return std::to_string(prefetchRamMb);
  if (key == "prefetch_join")
    return onoff(prefetchJoin);
  if (key == "prefetch_depth")
    return std::to_string(prefetchDepth);
  if (key == "prefetch_bridge_kb")
    return std::to_string(prefetchBridgeKb);
  if (key == "prefetch_threads")
    return std::to_string(prefetchThreads);
  if (key == "prefetch_map_cache_mb")
    return std::to_string(prefetchMapCacheMb);
  if (key == "meta_flush_seconds")
    return std::to_string(metaFlushSeconds);
  if (key == "revalidate_seconds")
    return std::to_string(revalidateSeconds);
  if (key == "revalidate_after")
    return formatDuration(static_cast<uint64_t>(std::max(revalidateSeconds, 0)));
  if (key == "open_retries")
    return std::to_string(openRetries);
  if (key == "open_retry_base_ms")
    return std::to_string(openRetryBaseMs);
  if (key == "open_retry_max_ms")
    return std::to_string(openRetryMaxMs);
  if (key == "disable")
    return onoff(disable);
  if (key == "transpose")
    return onoff(transpose);
  if (key == "announce")
    return onoff(announce);
  if (key == "copy_detect")
    return onoff(copyDetect);
  if (key == "max_read_fraction")
    return std::to_string(maxReadFraction);
  if (key == "recompress")
    return onoff(recompress);
  if (key == "recompress_keep_originals")
    return onoff(recompressKeepOriginals);
  if (key == "check_origin_integrity")
    return onoff(checkOriginIntegrity);
  if (key == "failover")
    return onoff(failover);
  if (key == "logical_name_prefixes")
    return logicalNamePrefixes;
  if (key == "mixed_maps")
    return onoff(mixedMaps);
  if (key == "replica_direct_io")
    return onoff(replicaDirectIo);
  if (key == "complete_chunks")
    return onoff(completeChunks);
  if (key == "recompress_codecs")
    return join(recompressCodecs);
  if (key == "trace")
    return trace.empty() ? "off" : trace;
  if (key == "trace_sample")
    return std::to_string(traceSample);
  if (key == "keep_cgi")
    return join(keepCgi);
  if (key == "allow")
    return join(allowHosts);
  if (key == "deny")
    return join(denyHosts);
  if (key == "log")
    return Log::spec(); // the logger holds it: one per process
  return "?";
}

} // namespace ucache
