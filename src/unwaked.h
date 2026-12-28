// unwaked - directory cache for Unraid user shares
//
// One header for the whole daemon: logging and config (util.cpp), the union
// directory tree (tree.cpp), branches, spin state and the harvester
// (branches.cpp), fanotify (events.cpp), the FUSE file system (fs.cpp) and the
// supervisor (main.cpp).
#pragma once

#define FUSE_USE_VERSION 317

// Test hooks (files in the run dir that CI uses to steer a race or a failure; they only
// work with --branch). Built into CI and beta builds; the release build of a stable
// version sets UNWAKE_TEST_HOOKS=0 and leaves them out.
#ifndef UNWAKE_TEST_HOOKS
#define UNWAKE_TEST_HOOKS 1
#endif
#include <fuse_lowlevel.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <memory>
#include <condition_variable>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <sys/stat.h>

// ---------------------------------------------------------------------------
// Logging (util.cpp)
// ---------------------------------------------------------------------------
void log_open(const std::string& file);
void log_follow();      // reopen the log if the file at its path was replaced
void log_info (const std::string& m);
void log_warn (const std::string& m);
void log_err  (const std::string& m);
void log_debug(const std::string& m);
extern std::atomic<bool> g_debug;

// ---------------------------------------------------------------------------
// Config (util.cpp)
// ---------------------------------------------------------------------------
struct Config {
    // fixed paths, overridable on the command line for tests
    std::string mountpoint = "/mnt/user";
    std::string disks_ini  = "/var/local/emhttp/disks.ini";
    std::string var_ini    = "/var/local/emhttp/var.ini";
    std::string stop_hook  = "/usr/local/emhttp/plugins/unwake/event/unmounting_disks";   // sends SIGUSR1 on array stop
    std::string cfg_file   = "/boot/config/plugins/unwake/unwake.cfg";
    std::string defaults_file = "/usr/local/emhttp/plugins/unwake/unwake.cfg.default";   // every setting and its default
    std::string log_file   = "/var/log/unwake.log";
    std::string run_dir    = "/var/run/unwake";
    std::string shares_dir = "/boot/config/shares";   // Unraid's share settings
    std::vector<std::string> branch_args;   // --branch name=path[,rotational]: no disks.ini

    // settings: unwake.cfg over unwake.cfg.default (load_config), which holds the defaults
    bool        debug        = false;       // LOG_LEVEL=debug
    std::atomic<bool> harvest{false};
    std::atomic<bool> direct_reads{false};  // DATA_PATH=direct: reads of files on one known disk skip shfs
    std::atomic<bool> change_direct{false}; // CHANGE_PATH=existing: changes to a name on one known disk skip shfs
    std::atomic<bool> return_ram{false};    // RETURN_RAM=yes: hand freed memory back after the kernel forgot many names
    std::vector<std::string> excluded_explicit, included_explicit;   // EXCLUDED_SHARES, INCLUDED_SHARES
    // effective set, sorted: explicit exclusions plus shares that live on SSD pools only.
    // Replaced as a whole; readers take a snapshot (std::atomic_load)
    std::shared_ptr<const std::vector<std::string>> excluded_shares = std::make_shared<std::vector<std::string>>();
    // union paths below a mount fanotify can't watch (overlay, tmpfs, ...): never cached
    std::shared_ptr<const std::vector<std::string>> uncached_paths = std::make_shared<std::vector<std::string>>();
    std::string verify_log   = "/var/log/unwake-verify.log";
    std::atomic<bool> verify{false};        // VERIFY=yes (a beta build verifies anyway)
    std::atomic<long> verify_rate{1};       // VERIFY_RATE: folders per second and disk
    std::atomic<long> verify_interval{0};   // VERIFY_INTERVAL: seconds from the end of a pass to the next
    long        log_max_mb   = 1;           // LOG_MAX_SIZE_MB
    long        log_trim_mb  = 1;           // LOG_TRIM_SIZE_MB
    std::atomic<long> log_keep_reads{1};    // LOG_KEEP_READS, LOG_KEEP_WRITES: requests kept to explain a spin-up
    std::atomic<long> log_keep_writes{1};
    std::unordered_map<std::string, std::string> in_effect;   // every setting as in use (unwaked --page-info)
};
extern Config g_cfg;
static constexpr long LOG_KEEP_MIN = 100, LOG_KEEP_MAX = 1000000;   // LOG_KEEP_*: about 200 bytes each
// false: unwake.cfg.default missing or broken - nothing changed. warn: what to log
bool load_config(std::vector<std::string>& warn);
std::string trim(const std::string& s);
std::vector<std::string> split(const std::string& s, char sep);
std::string join_path(const std::string& dir, const std::string& name);   // "" + "a" = "a"
std::string path_dir(const std::string& rel);    // "a/b/c" -> "a/b", "a" -> ""
std::string path_base(const std::string& rel);   // "a/b/c" -> "c", "a" -> "a"
std::string human_count(uint64_t n);
std::string fmt_secs(long s);
std::string fmt_time(time_t t, const char* fmt = "%Y-%m-%d %H:%M:%S");   // local time
int64_t     now_ms();
// KEY=value lines, values unquoted, by [section] ("" before the first); # comments
using IniSection = std::unordered_map<std::string, std::string>;
std::unordered_map<std::string, IniSection> read_ini(const std::string& file);
// /proc/self/mountinfo, in its order (the last one at a path is on top)
struct MountInfo { int id = -1; unsigned major = 0, minor = 0; std::string mountpoint, fstype, source; };
std::vector<MountInfo> mountinfo();
long proc_status(const std::string& file, const char* key);   // "Tgid:" etc. of /proc/<pid>/status, 0 if absent
// replaces path whole, mode 0644 whatever the umask (the worker runs with umask 0)
bool replace_file(const std::string& path, const std::string& tmp, const std::string& s);
// opens path for appending, created 0644 whatever the umask; nullptr if it can't
FILE* append_file(const std::string& path);
// Cut a log file down to its newest keep bytes (whole lines), marker first; false: left as it was
bool cut_to_tail(const std::string& file, off_t keep, const std::string& marker = "");
// this thread's name in /proc/<pid>/task/<tid>/comm (15 characters at most), so tools like
// Unspin tell a request thread (uw-req) from a background one; the main thread stays "unwaked".
// Unspin's spin-up trace relies on these: process "unwaked", request threads "uw-req", every
// background thread "uw-..." - tell Unspin before changing them
void thread_name(const std::string& name);
void background_priority();   // this thread: idle I/O class, nice 10 (reading disks behind everything else)

// ---------------------------------------------------------------------------
// Union directory tree (tree.cpp)
// ---------------------------------------------------------------------------
// Branch = one file system shfs merges into /mnt/user: an array disk or a pool.
// A Mask has one bit per branch index. At most 64 branches; beyond that the
// per-branch knowledge is switched off and only passthrough listings are served.
using Mask = uint64_t;
constexpr int MAX_BRANCHES = 64;
inline Mask bit(int b) { return Mask(1) << b; }

struct Attr {
    uint32_t mode = 0, uid = 0, gid = 0, nlink = 0;
    uint64_t size = 0, blocks = 0;
    int64_t  atime = 0, mtime = 0, ctime = 0;
    uint32_t atime_ns = 0, mtime_ns = 0, ctime_ns = 0;
    uint32_t rdev = 0;
    uint32_t blksize = 4096;
    void from(const struct stat& st);
    void to(struct stat& st, uint64_t ino) const;
};

struct DirNode;
using Xattrs = std::vector<std::pair<std::string, std::string>>;

struct Entry {
    Attr     attr;
    Mask     mask      = 0;      // branches known to hold this name
    bool     has_attr  = false;
    int8_t   attr_from = -1;     // branch the attr was read from, -1 = from shfs
    bool     is_dir    = false;  // valid even without attr (from d_type)
    uint8_t  dtype     = 0;      // DT_* for readdir without attr
    std::shared_ptr<const Xattrs> xattrs;   // known xattrs (empty = none), null = unknown
    std::unique_ptr<DirNode> dir;      // cached listing below this name, if any
};

// Should a stat read from branch b replace e's attr? A name on several branches
// shows the attr of the first one in shfs's order (pools, then disk1, disk2, ...);
// what shfs reported is replaced by a stat of that first branch only. Call with b's
// bit already in e.mask.
inline bool attr_from_branch_wins(const Entry& e, int b) {
    if (!e.has_attr) return true;
    if (e.attr_from >= 0) return b <= e.attr_from;
    return e.mask && b == __builtin_ctzll(e.mask);
}

// Is st an older look at the name than what e shows? Compared by ctime, which every change
// moves forward: fanotify reads a new name when its event comes, maybe before our own
// chown or the writes that followed, and must not overwrite what came after. Only for a
// name on one disk (copies on several disks have ctimes of their own) of the same type.
inline bool stat_older(const Entry& e, const struct stat& st) {
    if (!e.has_attr || __builtin_popcountll(e.mask) > 1) return false;
    if ((e.attr.mode & S_IFMT) != (st.st_mode & S_IFMT)) return false;
    if (st.st_ctim.tv_sec != e.attr.ctime) return st.st_ctim.tv_sec < e.attr.ctime;
    return (uint32_t)st.st_ctim.tv_nsec < e.attr.ctime_ns;
}

// Change counters. A reader that asks shfs or a disk and then writes what it learned
// into the tree takes a PathSnap first and writes only if nothing changed meanwhile;
// otherwise fanotify, which always re-checks the disk, has the last word. The counters
// count changes on the disk, not changes of the tree: a removal of a name the tree
// doesn't have bumps them too, and a change in a folder the tree doesn't have bumps
// the global untraced counter. Values come from one sequence, so a folder that was
// dropped and built again never shows an old value.
uint64_t tree_seq();

struct DirNode {
    DirNode*           parent = nullptr;
    const std::string* name   = nullptr;   // key of this dir in parent->entries
    std::unordered_map<std::string, Entry> entries;
    Mask     known       = 0;      // branches whose slice of this dir is fully known
    bool     pt_complete = false;  // union listing complete (from shfs), kept current since
    uint32_t dirty       = 0;      // disks with a change here since their reader cleared the bit
                                   // (bit b % 32; it fills the padding after pt_complete: no extra RAM)
    uint64_t gen         = tree_seq();     // names came, went or moved
    uint64_t agen        = gen;            // an entry's attributes or xattrs changed
    Entry*   self_entry() const;   // this dir's entry in its parent (null for the root)
};
// on: the disks the change was on (a change through shfs: all, its disk isn't known).
// The harvester and the verifier read one disk's slice and look only at its bit, so a
// download on the cache doesn't disturb reading the same folder on disk3.
inline uint32_t dbit(int b) { return uint32_t(1) << (b % 32); }   // a disk's dirty bit
constexpr uint32_t ALL_DISKS = ~uint32_t(0);
inline void touch(DirNode* d, uint32_t on = ALL_DISKS)      { d->gen = d->agen = tree_seq(); d->dirty |= on; }
inline void touch_attr(DirNode* d, uint32_t on = ALL_DISKS) { d->agen = tree_seq(); d->dirty |= on; }
extern uint64_t g_untraced;        // changes in folders not in the tree (tree lock held)

// what a reader saw before asking shfs or a disk about names in dir
struct PathSnap {
    std::vector<uint64_t> gens;    // root .. the deepest folder of the path the tree has
    uint64_t agen = 0;             // of dir itself, if the tree has it
    size_t   want = 0;             // levels of the full path (root included)
    uint64_t untraced = 0;
};
PathSnap tree_snap(const std::string& dir);                       // takes the lock
bool     tree_snap_ok(const std::string& dir, const PathSnap& s, bool attrs);   // lock held

struct Tree {
    std::shared_mutex mu;
    DirNode root;
    Mask    all = 0;              // indexes of branches in use
    bool    per_branch = true;    // false: more than MAX_BRANCHES branches
    std::atomic<uint64_t> dirs{1}, entries{0};
};
extern Tree g_tree;

std::vector<std::string> split_path(const std::string& rel);
DirNode* tree_find(const std::string& rel);                      // lock held
// on (here and in tree_erase): the disks the change is on, for DirNode::dirty
DirNode* tree_ensure(const std::string& rel, Mask present, uint32_t on = ALL_DISKS);   // lock held (exclusive)
// the xattrs of a path (no symlinks followed); null if unreadable or bigger than
// what's worth keeping. "none" is one shared empty set, so it costs no memory.
std::shared_ptr<const Xattrs> read_xattrs(const std::string& path, int* err = nullptr);
bool     tree_servable(const DirNode* d);                        // lock held
bool     tree_all_known(const DirNode* d);                       // every branch slice known
bool     tree_known_on(const DirNode* d, Mask b);                // branch b's slice known (present or absent)
bool     tree_cacheable(const std::string& rel);                 // excluded shares
void     tree_erase(DirNode* d, const std::string& name, uint32_t on = ALL_DISKS);   // lock held (exclusive)
void     tree_count_add(const Entry& e, int sign);
void     tree_clear_branch(int b);                                // lock held (exclusive)
void     tree_count_dirs(std::vector<uint64_t>& n);               // lock held: folders known per branch
void     tree_clear_all();                                        // lock held (exclusive)
void     tree_forget(const std::string& rel);                     // lock held (exclusive): drop what's known below rel

// ---------------------------------------------------------------------------
// Branches, spin state and harvester (branches.cpp)
// ---------------------------------------------------------------------------
struct Branch {
    std::string name;                    // "disk1", "cache"
    std::string root;                    // "/mnt/disk1"
    std::vector<std::string> devices;    // "sdb", ... (pool members)
    bool        rotational = true;
    std::atomic<bool> up{false};         // spinning (or not a spinning disk)
    std::atomic<bool> harvested{false};  // full walk done, slices known
    std::atomic<bool> harvesting{false};
    std::atomic<bool> untracked{false};  // a mount below it couldn't be watched
    std::atomic<int64_t> harvest_ms{0};  // duration of the last full walk
    std::atomic<int64_t> harvested_at{0};
    std::atomic<uint64_t> harvest_dirs{0}, harvest_entries{0};
};
extern std::vector<std::unique_ptr<Branch>> g_branches;
bool  branches_load();                   // disks.ini or --branch; false if none
void  spin_poll();                       // refresh Branch::up
int   branch_of_path(const std::string& abs, std::string& rel);   // -1 if none
// one directory of a branch, as on the disk (names, stat, xattrs); false: gone or unreadable
struct Item { std::string name; Attr attr; bool is_dir; uint8_t dtype; dev_t dev; std::shared_ptr<const Xattrs> xattrs; };
bool  read_slice(const std::string& abs, std::vector<Item>& out);
void  harvester_start();                 // also starts the verifier (verify.cpp)
void  harvester_stop();
void  harvester_restart(int b);          // re-walk later (after a lost event)
bool  array_stopping();                  // var.ini says the array is going down
bool  services_running();                // Docker or libvirt still run (they stop before the disks are unmounted)
void  apply_exclusions();                // effective excluded shares from config + share settings
void  recompute_exclusions();            // SSD-pool-only shares: passed through unless an array disk holds them
int pool_branch_of(const std::string& share);   // the pool a pool-only share is reached on directly, or -1
std::string pool_only_json();            // {"share": {"known": 0|1, "on": ["disk2"]}}
std::vector<std::string> pool_only_shares();   // by their share settings, sorted
bool exclusive_candidate(const std::string& share);   // could be one of Unraid's exclusive shares now

// ---------------------------------------------------------------------------
// Verifier (verify.cpp): compares the tree with the disks, slowly, while they spin
// ---------------------------------------------------------------------------
void  verify_start();
void  verify_stop();
bool  verify_on();                       // VERIFY=yes, or a beta build
constexpr int64_t VERIFY_CONFIRM_MS = 5000;   // a difference counts if a second look this much later shows it too
std::string verify_json(int b);          // {"state":"waiting|running|done","checked","total","found","repaired","pending","done_at"}

// ---------------------------------------------------------------------------
// fanotify (events.cpp)
// ---------------------------------------------------------------------------
bool  events_start();                    // false: fanotify unavailable, no caching
void  events_stop();
void  events_rescan_mounts();            // pick up new ZFS datasets etc.
bool  events_dev_watched(dev_t dev);     // a file system we get change events for
extern std::atomic<uint64_t> g_events;

// ---------------------------------------------------------------------------
// FUSE (fs.cpp)
// ---------------------------------------------------------------------------
struct Stats {
    std::atomic<uint64_t> lookup_hit{0}, lookup_neg{0}, lookup_miss{0};
    std::atomic<uint64_t> getattr_hit{0}, getattr_miss{0};
    std::atomic<uint64_t> readdir_hit{0}, readdir_miss{0};
    std::atomic<uint64_t> xattr_hit{0}, xattr_miss{0};
    std::atomic<uint64_t> open_direct{0}, open_shfs{0}, change_direct{0};
    std::atomic<uint64_t> xattr_direct{0};     // xattr requests for a name on one disk, sent to that disk
    std::atomic<uint64_t> pool_direct{0};      // requests in pool-only shares answered by their pool, not shfs
};
extern Stats g_stats;
extern int   g_shfs_fd;                  // O_PATH fd of shfs, under our mount
extern std::atomic<bool> g_passthrough;  // kernel FUSE passthrough in use
extern std::atomic<bool> g_caching;      // cache in use (off while draining)
const struct fuse_lowlevel_ops* fs_ops();
size_t fs_node_count();   // names the kernel holds an inode for
extern std::atomic<uint64_t> g_nodes_forgotten;   // names the kernel let go of, ever

// request loop (loop.cpp): runs until the session ends; returns 0 or -errno
int  loop_run(struct fuse_session* se, int max_threads, int max_idle);
bool loop_pause(int timeout_ms);   // true: no request in progress, none being read
void loop_resume();
void loop_finish();                // after a hand-over: the threads end, loop_run returns
// requests passed to shfs (they may wake a disk), kept briefly to explain a spin-up
// to: a rename's target; note: shown after the path; mask: the disks it reached, 0 = work it out
void note_shfs(const char* op, const std::string& rel, const std::string& to = {}, const std::string& note = {},
               Mask mask = 0);
// requests that may have reached branch b: writes from the last 2 minutes (the journal
// reaches the disk up to a minute later), everything else from the last 30 s. shfs
// looks a path up on every disk, so every request to shfs counts; holding: how many
// of them were for a folder b holds (marked "on <disk>" in the lines). Requests that
// went straight to one disk count only for that one. window: the time this covers, for a
// log line ("in the 30s before (writes: 2m)"); shorter when there were too many requests.
std::vector<std::string> shfs_for(int b, size_t max, size_t& total, size_t& holding, std::string& window);
// the most requests that came within the time shfs_for covers (reads 30 s, writes 2 min), since this process started
void shfs_peaks(uint64_t& reads, uint64_t& writes);
// the last requests passed to shfs for names in dir (of those still kept, any age)
std::vector<std::string> shfs_recent(const std::string& dir, size_t max);
// the requests waiting 1 s or more for a disk, in /var/run/unwaked.inflight for Unspin (only its
// pre-trace stable reads it; dropping it waits for Florian's word); those that reached a sleeping
// disk, by FUSE request ID, in /var/run/unwaked.asleep (Unspin's trace reads it; keep format 1)
// (who sent them, what, which disk); stop removes the files if they are ours
void inflight_start();
void inflight_stop();
