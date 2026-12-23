// fs.cpp - the FUSE file system on /mnt/user
//
// Stacked on top of shfs: g_shfs_fd is an O_PATH handle to the shfs root taken
// before our mount covered it, and every passthrough call is relative to it
// (*at() calls, or /proc/self/fd/N/... where no *at() exists). Nothing here may
// ever resolve a path under /mnt/user by name: that would re-enter us.
//
// Metadata (lookup, getattr, readdir, getxattr, listxattr) is answered from the
// union tree when it can be; everything else goes to shfs and updates the tree.
// File data uses kernel FUSE passthrough when available, so Unwake adds no page
// cache of its own; reads of a file that lives on exactly one known disk go to
// that disk directly (DATA_PATH=direct), skipping shfs.
#include "unwaked.h"

#include <deque>
#include <cstring>
#include <fstream>
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/fsuid.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <unistd.h>

Stats             g_stats;
int               g_shfs_fd = -1;
std::atomic<bool> g_passthrough{false};
std::atomic<bool> g_caching{true};

static constexpr double ENTRY_TIMEOUT = 1.0;
static constexpr double ATTR_TIMEOUT  = 1.0;
static constexpr uint64_t FUSE_UNKNOWN_INO = 0xffffffff;

// ---------------------------------------------------------------------------
// What went to shfs lately: when a disk spins up, the log lists these
// ---------------------------------------------------------------------------
struct ShfsReq { int64_t ms; const char* op; std::string rel, to, note; Mask mask; std::string who; };
static std::mutex _req_mu;
// Reads and writes apart: a busy server sends hundreds of reads a second, which must not
// push out the writes (they count for longer). How many of each are kept: LOG_KEEP_READS,
// LOG_KEEP_WRITES. lost: the time of the newest request pushed out.
struct ReqLog {
    std::atomic<long>& cap;
    std::deque<ShfsReq> v = {};
    int64_t lost = 0;
    void put(ShfsReq&& r) {
        v.push_back(std::move(r));
        for (size_t n = (size_t)std::max(1L, cap.load()); v.size() > n; v.pop_front()) lost = std::max(lost, v.front().ms);
    }
};
// The most requests that came within a window, for the settings page's recommended values:
// one count per second, and their running sum
struct ReqPeak {
    std::vector<uint32_t> per_s;
    int64_t at = 0;            // the second counted last
    uint64_t sum = 0, peak = 0;
    explicit ReqPeak(int64_t window_ms) : per_s((size_t)(window_ms / 1000 + 1)) {}
    void count(int64_t ms) {
        int64_t s = ms / 1000, n = (int64_t)per_s.size();
        if (s > at) {
            for (int64_t k = std::max(at + 1, s - n + 1); k <= s; k++) { sum -= per_s[k % n]; per_s[k % n] = 0; }
            at = s;
        }
        per_s[at % n]++;       // the clock set back: counts for the last second
        peak = std::max(peak, ++sum);
    }
};
static constexpr size_t REQ_RING_OLD = 512;  // versions up to 2026.12.22 kept the last 512, reads and writes together
static ReqLog _reads{g_cfg.log_keep_reads}, _writes{g_cfg.log_keep_writes};
static constexpr int64_t REQ_WINDOW = 30000, REQ_WINDOW_WRITE = 120000;   // what a spin-up names
static ReqPeak _reads_peak{REQ_WINDOW}, _writes_peak{REQ_WINDOW_WRITE};
static constexpr size_t XATTR_BUF = 65536;   // the most a name list or value can be (XATTR_LIST_MAX, XATTR_SIZE_MAX)

// Who sent the request being handled on this thread (FUSE gives the caller's thread id),
// named only with debug logging: "qemu-img 1234, parent php-fpm 99"
static thread_local pid_t t_caller = 0;

// Requests in progress, one slot per request thread: the watchdog (inflight_start) lists
// those waiting 1 s or more, so Unspin can name who spun up a disk. A program waiting for
// a FUSE answer sleeps in state S, not D: only we know who asked. Uncontended locks on
// the hot path; the watchdog takes each one for a moment every 500 ms.
struct Slot {
    std::mutex mu;
    bool busy = false;         // a request is being handled
    bool disk = false;         // it went to shfs or a disk (note_shfs), or works on an open file
    pid_t tid = 0;
    int64_t start = 0;         // epoch ms
    const char* op = nullptr;  // FUSE op, as Unspin names it
    const char* note_op = nullptr;   // note_shfs's op ("readdir", "open (write)", ...)
    fuse_ino_t ino = 0;
    std::string rel, to;       // from note_shfs; empty: the path of ino
    Mask mask = 0;
};
static constexpr size_t SLOTS = 256;     // the request loop runs at most 64 threads
static Slot _slots[SLOTS];
static std::atomic<bool> _slot_used[SLOTS];
struct SlotRef { Slot* s = nullptr; ~SlotRef() { if (s) _slot_used[s - _slots] = false; } };
static thread_local SlotRef t_slot;
static Slot* my_slot() {
    if (t_slot.s) return t_slot.s;
    for (size_t i = 0; i < SLOTS; i++) {
        bool f = false;
        if (_slot_used[i].compare_exchange_strong(f, true)) return t_slot.s = &_slots[i];
    }
    return nullptr;
}

// The request on this thread, for the list of requests that reached a sleeping disk (asleep_*)
static thread_local uint64_t t_unique = 0;        // its FUSE request ID (fuse_in_header.unique)
static thread_local const char* t_op = nullptr;   // FUSE op, as Unspin names it
static thread_local int64_t t_start = 0;          // epoch ms
static thread_local bool t_asleep = false;        // it has an entry in that list
static Mask down_disks();
static void asleep_note(const char* note_op, Mask mask, const std::string& rel, const std::string& to);
static void asleep_file(fuse_ino_t ino, Mask disks);
static void asleep_done();
static Mask fi_disks(struct fuse_file_info* fi, fuse_ino_t& ino);
template <typename T> static Mask arg_disks(T, fuse_ino_t&) { return 0; }
static Mask arg_disks(struct fuse_file_info* fi, fuse_ino_t& ino) { return fi_disks(fi, ino); }

[[maybe_unused]] static fuse_ino_t first_ino() { return 0; }
template <typename T, typename... R> static fuse_ino_t first_ino(T t, R...) {
    if constexpr (std::is_same_v<T, fuse_ino_t>) return t;
    else return 0;
}

template <auto F> struct Caller;
template <typename... A, void (*F)(fuse_req_t, A...)>
struct Caller<F> {
    static inline const char* op = nullptr;    // set in fs_ops(); nullptr: not tracked (forget)
    static inline bool on_file = false;        // works on an open file: always reaches a disk
    static void call(fuse_req_t req, A... a) {
        t_caller = fuse_req_ctx(req)->pid;
        t_unique = fuse_req_unique(req); t_op = op; t_start = now_ms(); t_asleep = false;
        Slot* s = op ? my_slot() : nullptr;
        if (s) {
            std::lock_guard<std::mutex> l(s->mu);
            s->busy = true; s->disk = on_file; s->tid = t_caller; s->start = t_start;
            s->op = op; s->note_op = nullptr; s->ino = first_ino(a...);
            s->rel.clear(); s->to.clear(); s->mask = 0;
        }
        if (on_file && op && down_disks()) {    // an open file's request reaches the disk it's on
            fuse_ino_t fino = 0;
            Mask m = 0;
            ((m |= arg_disks(a, fino)), ...);
            if (m) asleep_file(fino, m);
        }
        F(req, a...);
        if (s) { std::lock_guard<std::mutex> l(s->mu); s->busy = false; }
        if (t_asleep) asleep_done();
        t_op = nullptr;
    }
};

static std::string proc_line(const std::string& path) {
    std::ifstream f(path);
    std::string s;
    std::getline(f, s);
    return s;
}

static std::string caller_name(pid_t tid) {
    if (tid <= 0) return {};
    static std::mutex mu;
    static std::unordered_map<pid_t, std::pair<int64_t, std::string>> cache;   // tid -> (when, name)
    auto now = now_ms();
    {
        std::lock_guard<std::mutex> l(mu);
        auto it = cache.find(tid);
        if (it != cache.end() && it->second.first > now - 5000) return it->second.second;
    }
    std::string status = "/proc/" + std::to_string(tid) + "/status";
    pid_t tgid = (pid_t)proc_status(status, "Tgid:"), ppid = (pid_t)proc_status(status, "PPid:");
    if (tgid <= 0) tgid = tid;
    std::string comm = proc_line("/proc/" + std::to_string(tgid) + "/comm");
    std::string who = (comm.empty() ? std::string("?") : comm) + " " + std::to_string(tgid);
    if (ppid > 0) {
        std::string pc = proc_line("/proc/" + std::to_string(ppid) + "/comm");
        who += ", parent " + (pc.empty() ? std::string("?") : pc) + " " + std::to_string(ppid);
    }
    std::lock_guard<std::mutex> l(mu);
    if (cache.size() > 1024) cache.clear();
    cache[tid] = {now, who};
    return who;
}

// " [process]" for a debug line about the request on this thread
static std::string by() {
    if (!g_debug) return {};
    auto w = caller_name(t_caller);
    return w.empty() ? std::string() : " [" + w + "]";
}

static bool is_write(const char* op) {
    static const char* w[] = {"setattr", "mkdir", "rmdir", "unlink", "rename", "create", "mknod", "symlink",
                              "link", "setxattr", "removexattr", "open (write)"};
    for (auto x : w) if (!strcmp(op, x)) return true;
    return false;
}

void note_shfs(const char* op, const std::string& rel, const std::string& to, const std::string& note, Mask mask) {
    std::string who = g_debug ? caller_name(t_caller) : std::string();
    if (g_debug)
        log_debug("to " + (mask ? g_branches[__builtin_ctzll(mask)]->name : std::string("shfs")) + ": " + std::string(op) + " " + (rel.empty() ? "/" : rel) + (to.empty() ? "" : " -> " + to) +
                  (note.empty() ? "" : " " + note) + (who.empty() ? "" : " [" + who + "]"));
    if (Slot* s = t_slot.s) {
        std::lock_guard<std::mutex> l(s->mu);
        if (s->busy) { s->disk = true; s->note_op = op; s->rel = rel; s->to = to; s->mask = mask; }
    }
    asleep_note(op, mask, rel, to);
    std::lock_guard<std::mutex> l(_req_mu);
    ShfsReq r{now_ms(), op, rel, to, note, mask, std::move(who)};
    bool w = is_write(op);
    (w ? _writes_peak : _reads_peak).count(r.ms);
    (w ? _writes : _reads).put(std::move(r));
}

// The request on this thread is about to wait on a disk: list it for Unspin now, before the
// call that waits (note_shfs records it in the ring afterwards, once it's known to have gone
// that way)
static void slot_disk(const char* op, const std::string& rel, Mask mask) {
    if (Slot* s = t_slot.s) {
        std::lock_guard<std::mutex> l(s->mu);
        if (s->busy) { s->disk = true; s->note_op = op; s->rel = rel; s->to.clear(); s->mask = mask; }
    }
    asleep_note(op, mask, rel, {});
}

// Disks shfs may touch for a name in dir: the ones holding dir. Walks down while the
// tree is sure of a level; where it isn't, the last sure level bounds it. All disks if
// the tree knows nothing. shfs looks a name up on every disk with its directory.
static Mask disks_of_dir(const std::string& dir) {
    if (!g_tree.per_branch || !g_caching) return g_tree.all;
    std::shared_lock<std::shared_mutex> l(g_tree.mu);
    Mask m = g_tree.all;
    DirNode* d = &g_tree.root;
    bool sure = (d->known & g_tree.all) == g_tree.all;
    for (auto& c : split_path(dir)) {
        if (!sure) break;
        auto it = d->entries.find(c);
        if (it == d->entries.end() || !it->second.mask) break;
        m = it->second.mask;                    // a sure level knows its entries' disks
        if (!it->second.dir) break;             // not read (a share passed to shfs): bounded by that
        d = it->second.dir.get();
        sure = tree_all_known(d);
    }
    return m;
}

// "12:00:01 lookup media/x -> media/y note [process]"
static std::string req_line(const ShfsReq& r, const char* time_fmt) {
    return fmt_time(r.ms / 1000, time_fmt) + " " + r.op + " " + (r.rel.empty() ? "/" : r.rel) +
           (r.to.empty() ? "" : " -> " + r.to) + (r.note.empty() ? "" : " " + r.note) +
           (r.who.empty() ? "" : " [" + r.who + "]");
}

// The disks a request passed to shfs may read: shfs looks the path up on every disk with
// its folder (a folder listing: on every disk with the folder itself)
static Mask shfs_disks(const char* op, const std::string& rel, const std::string& to) {
    bool own = !strcmp(op, "readdir") || rel.find('/') == std::string::npos;
    Mask m = disks_of_dir(own ? rel : path_dir(rel));
    if (!to.empty()) m |= disks_of_dir(path_dir(to));
    return m;
}

// "30s", or less if requests from that time were already pushed out
static std::string req_covers(const ReqLog& q, int64_t now, int64_t window, bool& cut) {
    int64_t t = now - q.lost;
    if (t >= window) return fmt_secs(window / 1000);
    cut = true;
    return t < 1000 ? std::string("less than 1s") : fmt_secs(t / 1000);
}

void shfs_peaks(uint64_t& reads, uint64_t& writes) {
    std::lock_guard<std::mutex> l(_req_mu);
    reads = _reads_peak.peak;
    writes = _writes_peak.peak;
}

std::vector<std::string> shfs_for(int b, size_t max, size_t& total, size_t& holding, std::string& window) {
    std::vector<ShfsReq> v;
    auto now = now_ms();
    {
        std::lock_guard<std::mutex> l(_req_mu);
        for (auto& r : _reads.v) if (r.ms >= now - REQ_WINDOW) v.push_back(r);
        for (auto& r : _writes.v) if (r.ms >= now - REQ_WINDOW_WRITE) v.push_back(r);
        bool cut = false;
        auto rd = req_covers(_reads, now, REQ_WINDOW, cut), wr = req_covers(_writes, now, REQ_WINDOW_WRITE, cut);
        window = "in the " + rd + " before (writes: " + wr + (cut ? "; too many requests to list older ones" : "") + ")";
    }
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.ms < b.ms; });
    Mask want = g_tree.per_branch && b >= 0 ? bit(b) : ~Mask(0);
    std::vector<std::pair<const ShfsReq*, bool>> hit;   // request, for a folder on b
    holding = 0;
    for (auto& r : v) {
        if (r.mask) {   // went straight to that disk
            if (r.mask & want) hit.push_back({&r, true});
            continue;
        }
        bool on = shfs_disks(r.op, r.rel, r.to) & want;
        if (on) holding++;
        hit.push_back({&r, on});
    }
    total = hit.size();
    std::string bname = b >= 0 && (size_t)b < g_branches.size() ? g_branches[b]->name : std::string();
    std::vector<std::string> out;
    for (size_t i = hit.size() > max ? hit.size() - max : 0; i < hit.size(); i++) {
        auto& r = *hit[i].first;
        out.push_back(req_line(r, "%H:%M:%S") +
                      (r.mask ? " (straight to " + bname + ")" : hit[i].second ? " (folder on " + bname + ")" : ""));
    }
    return out;
}

std::vector<std::string> shfs_recent(const std::string& dir, size_t max) {
    std::vector<ShfsReq> v;
    {
        std::lock_guard<std::mutex> l(_req_mu);
        for (auto* q : {&_reads, &_writes})
            for (auto& r : q->v) {
                if (r.to.empty() && r.rel.compare(0, dir.size(), dir)) continue;   // most: not below dir
                if (path_dir(r.rel) == dir || r.rel == dir || (!r.to.empty() && path_dir(r.to) == dir)) v.push_back(r);
            }
    }
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.ms < b.ms; });
    std::vector<std::string> out;
    for (size_t i = v.size() > max ? v.size() - max : 0; i < v.size(); i++) {
        out.push_back(req_line(v[i], "%m-%d %H:%M:%S"));
    }
    return out;
}

// An error for the client. Expected ones only in the debug log.
static void fail(fuse_req_t req, const char* op, const std::string& rel, int e) {
    if (e == EIO || e == ENOTCONN || e == ESTALE || e == EBADF || e == ENOMEM || e == EFAULT || e == EINVAL)
        log_warn(std::string(op) + " " + rel + ": " + strerror(e));
    else if (e != ENOENT && e != ENODATA && e != EEXIST && e != ENOTEMPTY)
        log_debug(std::string(op) + " " + rel + ": " + strerror(e));
    fuse_reply_err(req, e);
}

// ---------------------------------------------------------------------------
// Node table: FUSE node id <-> (parent, name)
// ---------------------------------------------------------------------------
struct Node {
    fuse_ino_t  parent = 0;
    std::string name;
    uint64_t    nlookup = 0;
    bool        unlinked = false;
    std::vector<int> wfds;    // open for writing: getattr asks the file itself
    // kernel passthrough: one backing file per inode, shared by all its opens (the
    // kernel refuses a second, different one with EIO)
    int      backing_id = 0;
    int      backing_fd = -1;   // our own open of the backing file: the truth for size and times
    uint32_t backing_refs = 0;
    bool     backing_read = false, backing_write = false;   // what the backing file allows
};
static std::mutex _nmu;
std::atomic<uint64_t> g_nodes_forgotten{0};
static std::unordered_map<fuse_ino_t, Node> _nodes;
static std::unordered_map<std::string, fuse_ino_t> _children;
static fuse_ino_t _next_ino = 2;

static std::string ckey(fuse_ino_t p, const std::string& n) { return std::to_string(p) + "/" + n; }

static void nodes_init() {
    std::lock_guard<std::mutex> l(_nmu);
    Node root;
    root.nlookup = 1;
    _nodes[FUSE_ROOT_ID] = root;
}

// relative path of a node ("" = root); false if unknown or unlinked
static bool path_of(fuse_ino_t ino, std::string& out) {
    std::lock_guard<std::mutex> l(_nmu);
    std::vector<const std::string*> parts;
    while (ino != FUSE_ROOT_ID) {
        auto it = _nodes.find(ino);
        if (it == _nodes.end() || it->second.unlinked) return false;
        parts.push_back(&it->second.name);
        ino = it->second.parent;
    }
    out.clear();
    for (auto p = parts.rbegin(); p != parts.rend(); ++p) {
        if (!out.empty()) out += '/';
        out += **p;
    }
    return true;
}

// node for parent/name, with one more lookup reference (for an entry reply)
static fuse_ino_t node_ref(fuse_ino_t parent, const std::string& name) {
    std::lock_guard<std::mutex> l(_nmu);
    auto k = ckey(parent, name);
    auto it = _children.find(k);
    fuse_ino_t ino;
    if (it != _children.end()) ino = it->second;
    else {
        ino = _next_ino++;
        Node n;
        n.parent = parent;
        n.name = name;
        _nodes[ino] = n;
        _children[k] = ino;
    }
    _nodes[ino].nlookup++;
    return ino;
}

static void node_forget(fuse_ino_t ino, uint64_t n) {
    std::lock_guard<std::mutex> l(_nmu);
    auto it = _nodes.find(ino);
    if (it == _nodes.end() || ino == FUSE_ROOT_ID) return;
    it->second.nlookup = it->second.nlookup > n ? it->second.nlookup - n : 0;
    if (it->second.nlookup) return;
    if (!it->second.unlinked) {
        auto c = _children.find(ckey(it->second.parent, it->second.name));
        if (c != _children.end() && c->second == ino) _children.erase(c);
    }
    _nodes.erase(it);
    g_nodes_forgotten++;
}

static void node_unlinked(fuse_ino_t parent, const std::string& name) {
    std::lock_guard<std::mutex> l(_nmu);
    auto c = _children.find(ckey(parent, name));
    if (c == _children.end()) return;
    auto it = _nodes.find(c->second);
    if (it != _nodes.end()) it->second.unlinked = true;
    _children.erase(c);
}

static void node_renamed(fuse_ino_t op, const std::string& on, fuse_ino_t np, const std::string& nn, bool exchange) {
    std::lock_guard<std::mutex> l(_nmu);
    auto a = _children.find(ckey(op, on));
    fuse_ino_t ia = a == _children.end() ? 0 : a->second;
    auto b = _children.find(ckey(np, nn));
    fuse_ino_t ib = b == _children.end() ? 0 : b->second;
    if (ia) _children.erase(ckey(op, on));
    if (ib) _children.erase(ckey(np, nn));
    if (ia) { _nodes[ia].parent = np; _nodes[ia].name = nn; _children[ckey(np, nn)] = ia; }
    if (ib) {
        if (exchange) { _nodes[ib].parent = op; _nodes[ib].name = on; _children[ckey(op, on)] = ib; }
        else _nodes[ib].unlinked = true;
    }
}

// The inode's backing for an open that needs read and/or write: the existing one
// (another reference) or a new one. 0: no passthrough for it; -EBUSY: the existing
// backing can't do what this open needs (it had to be read-only, now opened for writing).
static int node_backing_get(fuse_req_t req, fuse_ino_t ino, int fd, bool rd, bool wr) {
    std::lock_guard<std::mutex> l(_nmu);
    auto it = _nodes.find(ino);
    if (it == _nodes.end()) return 0;
    Node& n = it->second;
    if (n.backing_id) {
        if ((rd && !n.backing_read) || (wr && !n.backing_write)) return -EBUSY;
        n.backing_refs++;
        return n.backing_id;
    }
    // Back every regular file with a read-write open of it, whatever this first open
    // needs: the kernel keeps this one backing for all later opens of the file, and a
    // writer coming after a reader must be able to share it. Only where that can't be
    // had (read-only file system, a file being executed: ETXTBSY) the open's own fd.
    int bfd = -1;
    bool brd = rd, bwr = wr;
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
        bfd = open(("/proc/self/fd/" + std::to_string(fd)).c_str(), O_RDWR | O_CLOEXEC | O_LARGEFILE | O_NOCTTY);
        if (bfd >= 0) brd = bwr = true;
    }
    if (bfd < 0) bfd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    int id = fuse_passthrough_open(req, bfd >= 0 ? bfd : fd);
    if (id <= 0) { if (bfd >= 0) close(bfd); return 0; }
    n.backing_id = id;
    n.backing_fd = bfd;
    n.backing_refs = 1;
    n.backing_read = brd;
    n.backing_write = bwr;
    return id;
}

static void node_backing_put(fuse_req_t req, fuse_ino_t ino) {
    int id = 0;
    {
        std::lock_guard<std::mutex> l(_nmu);
        auto it = _nodes.find(ino);
        if (it == _nodes.end() || !it->second.backing_id) return;
        Node& n = it->second;
        if (n.backing_refs && --n.backing_refs) return;
        id = n.backing_id;
        n.backing_id = 0;
        if (n.backing_fd >= 0) close(n.backing_fd);
        n.backing_fd = -1;
    }
    fuse_passthrough_close(req, id);
}

// while a file is open for writing, getattr asks the file itself: the backing file if
// there is one (writes through passthrough reach it, possibly straight on the disk,
// so shfs may not know the new size yet), else the writer's own fd
static int node_wfd(fuse_ino_t ino) {
    std::lock_guard<std::mutex> l(_nmu);
    auto it = _nodes.find(ino);
    if (it == _nodes.end() || it->second.wfds.empty()) return -1;
    return it->second.backing_fd >= 0 ? it->second.backing_fd : it->second.wfds.front();
}

static void node_wfd_add(fuse_ino_t ino, int fd, bool add) {
    std::lock_guard<std::mutex> l(_nmu);
    auto it = _nodes.find(ino);
    if (it == _nodes.end()) return;
    auto& v = it->second.wfds;
    if (add) v.push_back(fd);
    else v.erase(std::remove(v.begin(), v.end(), fd), v.end());
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
static const char* rp(const std::string& rel) { return rel.empty() ? "." : rel.c_str(); }
static std::string proc_path(const std::string& rel) {
    return "/proc/self/fd/" + std::to_string(g_shfs_fd) + (rel.empty() ? "" : "/" + rel);
}
static bool caching_for(const std::string& rel) { return g_caching && tree_cacheable(rel); }

// Where a request for rel goes when RAM can't answer it: shfs, or - for a share kept on
// one SSD pool with nothing on the array (pool_branch_of) - that pool directly. shfs
// would look the path up on every array disk first, and wake any whose folder entries
// the kernel has dropped. New names are placed by shfs only (create, mkdir, symlink, mknod);
// changes to existing names go there too unless CHANGE_PATH=existing (change_branch).
struct Via { int fd; int b; };     // b >= 0: straight to branch b
static int branch_fd(int b) {
    static std::mutex mu;
    static std::vector<int> fds;
    std::lock_guard<std::mutex> l(mu);
    if (fds.size() < g_branches.size()) fds.resize(g_branches.size(), -1);
    if (fds[b] < 0) fds[b] = open(g_branches[b]->root.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    return fds[b];
}
static Via via(const std::string& rel) {
    if (rel.empty() || !g_caching || caching_for(rel)) return {g_shfs_fd, -1};
    int b = pool_branch_of(rel.substr(0, rel.find('/')));
    int fd = b >= 0 ? branch_fd(b) : -1;
    return fd >= 0 ? Via{fd, b} : Via{g_shfs_fd, -1};
}
// CHANGE_PATH=existing: the disk a change to an existing name (delete, rename, link, setattr,
// an open for writing) goes to directly, skipping shfs: the one disk holding the name, when its
// folder is known on every disk - a name on two disks goes to shfs, which picks the copy - or the
// pool of a pool-only share (nothing of it on the array). Nothing new is placed here: names
// created stay shfs's to place. -1: through shfs. A wrong tree costs nothing - the name not on
// that disk after all (ENOENT), the request goes to shfs.
static int change_branch(const std::string& rel) {
    if (!g_cfg.change_direct || rel.find('/') == std::string::npos || !g_caching) return -1;   // not a share itself
    if (!caching_for(rel)) return via(rel).b;
    if (!g_tree.per_branch) return -1;
    std::shared_lock<std::shared_mutex> l(g_tree.mu);
    DirNode* d = tree_find(path_dir(rel));
    if (!d || !tree_all_known(d)) return -1;
    auto it = d->entries.find(path_base(rel));
    if (it == d->entries.end() || __builtin_popcountll(it->second.mask) != 1) return -1;
    int b = __builtin_ctzll(it->second.mask);
    return b < (int)g_branches.size() ? b : -1;
}

// The new name of a rename or link can be made on disk b, where the old one is: its folder is
// there, and no other disk holds the name (shfs would have to choose). Same pool for pool-only shares.
static bool target_on(const std::string& to, int b) {
    if (to.find('/') == std::string::npos) return false;
    if (!caching_for(to)) return via(to).b == b;
    std::string dir = path_dir(to);
    std::shared_lock<std::shared_mutex> l(g_tree.mu);
    DirNode* d = tree_find(dir);
    if (!d || !tree_all_known(d)) return false;
    DirNode* p = tree_find(path_dir(dir));
    if (!p) return false;
    auto pe = p->entries.find(path_base(dir));
    if (pe == p->entries.end() || !(pe->second.mask & bit(b))) return false;
    auto it = d->entries.find(path_base(to));
    return it == d->entries.end() || !(it->second.mask & ~bit(b));
}

// Where a change to the existing name rel goes: a pool-only share's pool (always), else the
// one disk holding it with CHANGE_PATH=existing, else shfs. *changed: the latter disk.
static Via change_via(const std::string& rel, bool* changed) {
    *changed = false;
    Via v = via(rel);
    if (v.b >= 0) return v;
    int b = change_branch(rel);
    if (b < 0) return v;
    *changed = true;
    return {branch_fd(b), b};
}

static std::string via_path(const Via& v, const std::string& rel) {
    return "/proc/self/fd/" + std::to_string(v.fd) + (rel.empty() ? "" : "/" + rel);
}
static void note_via(const char* op, const std::string& rel, const Via& v, const std::string& note = {}) {
    note_shfs(op, rel, {}, note, v.b >= 0 ? bit(v.b) : 0);
    if (v.b >= 0) g_stats.pool_direct++;
}

// Extended attributes of a name only one disk holds (its folder known on every disk): set
// and read on that disk. shfs would look the path up on every disk with the folder first,
// and wake those whose entries the kernel has dropped - Samba sets user.DOSATTRIB on
// folders. shfs keeps nothing of its own in user.* or the ACLs (it computes system.* ones
// on request: those still go to it). Not for the share root, or with DATA_PATH=shfs.
static int sole_branch(const std::string& rel) {
    if (!g_cfg.direct_reads || rel.find('/') == std::string::npos || !caching_for(rel) || !g_tree.per_branch) return -1;
    std::shared_lock<std::shared_mutex> l(g_tree.mu);
    DirNode* d = tree_find(path_dir(rel));
    if (!d || !tree_all_known(d)) return -1;
    auto it = d->entries.find(path_base(rel));
    if (it == d->entries.end() || __builtin_popcountll(it->second.mask) != 1) return -1;
    int b = __builtin_ctzll(it->second.mask);
    return (size_t)b < g_branches.size() ? b : -1;
}
static Via xattr_via(const std::string& rel, bool& sole) {
    int b = sole_branch(rel);
    int fd = b >= 0 ? branch_fd(b) : -1;
    sole = fd >= 0;
    return sole ? Via{fd, b} : via(rel);
}
static void note_xattr(const char* op, const std::string& rel, const Via& v, bool sole, const std::string& note = {}) {
    if (!sole) return note_via(op, rel, v, note);
    note_shfs(op, rel, {}, note, bit(v.b));
    g_stats.xattr_direct++;
}

// A name open for writing: its attributes from the file itself, like getattr. The kernel takes
// the size in a lookup or readdirplus reply as the truth (no writeback cache) and cuts the file
// to it; the tree's size is older (from the create, or not known at all while the writes go
// through a passthrough backing file), and the kernel asks again every second.
static void writer_attrs(fuse_ino_t ino, struct stat& st) {
    int fd = node_wfd(ino);
    struct stat w;
    if (fd >= 0 && fstat(fd, &w) == 0) { st = w; st.st_ino = ino; }
}

static void reply_entry(fuse_req_t req, fuse_ino_t parent, const std::string& name, const struct stat& st) {
    struct fuse_entry_param e = {};
    e.ino = node_ref(parent, name);
    e.attr = st;
    e.attr.st_ino = e.ino;
    writer_attrs(e.ino, e.attr);
    e.attr_timeout = ATTR_TIMEOUT;
    e.entry_timeout = ENTRY_TIMEOUT;
    if (fuse_reply_entry(req, &e) != 0) node_forget(e.ino, 1);
}

static void reply_negative(fuse_req_t req) {
    struct fuse_entry_param e = {};
    e.entry_timeout = ENTRY_TIMEOUT;
    fuse_reply_entry(req, &e);
}

// A share shfs shows as a symlink (Unraid's exclusive shares, see exclusive_candidate): shown
// the same, so emhttpd still sees it as exclusive and the kernel follows the link to the pool,
// past Unwake and shfs. Asked of shfs only for shares that may be one (on a pool, none of it on
// a known array disk: shfs finds the name on the pool). Its answer, with the link's target, is
// kept: asked again every few seconds only for a while after the start, a new answer or a change
// of the share's settings (shfs may take them up later than we see them), then rarely.
static constexpr int64_t LINK_CHECK = 5, LINK_RECHECK = 600;    // seconds
static int64_t link_settle() {
#if UNWAKE_TEST_HOOKS
    if (!g_cfg.branch_args.empty()) return 10;
#endif
    return 60;
}
static int64_t mono_secs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}
static bool shfs_link(const std::string& name, struct stat& st, std::string* target = nullptr) {
    if (name.empty() || name.find('/') != std::string::npos) return false;
    struct Known {
        int64_t asked, checked, since;      // shfs asked, settings looked at, last change of either
        bool link;
        struct stat st;
        std::string target;
        struct timespec cfg;                // mtime of the share's settings file
    };
    static std::mutex mu;
    static std::unordered_map<std::string, Known> known;
    bool candidate = exclusive_candidate(name);
    auto cfg_time = [&] {
        struct stat c;
        return stat((g_cfg.shares_dir + "/" + name + ".cfg").c_str(), &c) == 0 ? c.st_mtim : timespec{};
    };
    int64_t now = mono_secs();
    {
        std::lock_guard<std::mutex> l(mu);
        auto it = known.find(name);
        if (!candidate) {
            if (it != known.end()) known.erase(it);
            return false;
        }
        if (it != known.end()) {
            Known& k = it->second;
            if (now - k.checked >= LINK_CHECK) {
                k.checked = now;
                auto t = cfg_time();
                if (t.tv_sec != k.cfg.tv_sec || t.tv_nsec != k.cfg.tv_nsec) { k.cfg = t; k.since = now; k.asked = now - LINK_CHECK; }
            }
            if (now - k.asked < (now - k.since < link_settle() ? LINK_CHECK : LINK_RECHECK)) {
                if (k.link) { st = k.st; if (target) *target = k.target; }
                return k.link;
            }
            k.asked = now;      // one request asks, the others take the old answer meanwhile
        }
    }
    Known k{now, now, now, false, {}, {}, cfg_time()};
    note_shfs("getattr", name);
    if (fstatat(g_shfs_fd, name.c_str(), &k.st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(k.st.st_mode)) {
        char buf[PATH_MAX];
        note_shfs("readlink", name);
        auto n = readlinkat(g_shfs_fd, name.c_str(), buf, sizeof buf);
        if (n > 0 && n < (ssize_t)sizeof buf) { k.link = true; k.target.assign(buf, (size_t)n); }
    }
    std::lock_guard<std::mutex> l(mu);
    auto it = known.find(name);
    bool was = it != known.end() && it->second.link;
    if (k.link != was) log_info(name + (k.link ? " is an exclusive share (shfs shows it as a link to its pool): shown as that link"
                                             : " is no longer shown by shfs as a link (exclusive share): shown as a folder"));
    if (it != known.end() && k.link == was && k.target == it->second.target) k.since = it->second.since;
    if (k.link) { st = k.st; if (target) *target = k.target; }
    known[name] = k;
    return k.link;
}

// 1 = known (a filled), 0 = known absent, -1 = unknown
static int cache_get(const std::string& rel, Attr& a) {
    // a share's own entry in the root is kept current for every share, also those passed on
    bool top = rel.find('/') == std::string::npos;
    if (rel.empty() || !g_caching || (!top && !caching_for(rel))) return -1;
    struct stat ls;
    if (top && shfs_link(rel, ls)) { a.from(ls); return 1; }
    int b;
    {
        std::shared_lock<std::shared_mutex> l(g_tree.mu);
        DirNode* d = tree_find(path_dir(rel));
        if (!d) return -1;
        auto it = d->entries.find(path_base(rel));
        if (it == d->entries.end()) return tree_servable(d) ? 0 : -1;
        const Entry& e = it->second;
        if (!e.has_attr) return -1;
        a = e.attr;
        if (!S_ISREG(a.mode) || a.nlink < 2 || !e.mask) return 1;
        b = e.attr_from >= 0 ? e.attr_from : __builtin_ctzll(e.mask);
    }
    // A file with several names (hard links): a change through one of them - its mode, owner,
    // size, times, a name deleted - changes them all, but fanotify names only the one used and
    // the tree keeps attributes per name. While its disk spins, ask the disk (not shfs: no disk
    // wakes for it); while it sleeps nothing on it changes, and RAM is right. Not seen: a link
    // made straight on the disk to a name RAM shows with one link (only the new name is
    // reported) - the verifier corrects that one.
    if (b >= (int)g_branches.size() || !g_branches[b]->up) return 1;
    struct stat st;
    if (lstat((g_branches[b]->root + "/" + rel).c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return 1;
    a.from(st);
    std::unique_lock<std::shared_mutex> l(g_tree.mu);
    DirNode* d = tree_find(path_dir(rel));
    if (!d) return 1;
    auto it = d->entries.find(path_base(rel));
    if (it == d->entries.end() || !(it->second.mask & bit(b))) return 1;
    Entry& e = it->second;
    if (!attr_from_branch_wins(e, b) || stat_older(e, st)) return 1;
    e.attr.from(st);
    e.has_attr = true;
    e.attr_from = (int8_t)b;
    touch_attr(d);
    return 1;
}

// Tests only: <run_dir>/test-slow-<what> holds milliseconds to wait at a point where a
// change can race the request (only with --branch); nothing in other builds
#if UNWAKE_TEST_HOOKS
static void test_pause(const char* what) {
    if (g_cfg.branch_args.empty()) return;
    std::ifstream f(g_cfg.run_dir + "/test-slow-" + what);
    int ms = 0;
    if (f >> ms && ms > 0) usleep(ms * 1000);
}
#else
static inline void test_pause(const char*) {}
#endif

// Record a stat learned from shfs: s was taken before asking. If anything changed along
// the path meanwhile, nothing is written: fanotify brings the truth.
// The folder changed while we asked shfs: what we learned about a name still counts for its
// attributes if the tree has the name and our stat isn't older than the one it shows. Our own
// create, chown and writes come back as events too, read by fanotify maybe before we were done
// (owner root, size 0), and its own re-read waits a second. Lock held (exclusive).
static void attr_if_not_older(const std::string& rel, const struct stat& st) {
    DirNode* d = tree_find(path_dir(rel));
    if (!d) return;
    auto it = d->entries.find(path_base(rel));
    if (it == d->entries.end()) return;
    Entry& e = it->second;
    if (!e.has_attr || __builtin_popcountll(e.mask) > 1 || stat_older(e, st)) return;
    if ((e.attr.mode & S_IFMT) != (st.st_mode & S_IFMT)) return;
    e.attr.from(st);
    e.attr_from = -1;
    touch_attr(d);
}

static void cache_put(const std::string& rel, const struct stat& st, const PathSnap& s) {
    if (rel.empty() || !caching_for(rel)) return;
    auto dir = path_dir(rel);
    std::unique_lock<std::shared_mutex> l(g_tree.mu);
    if (!tree_snap_ok(dir, s, true)) return attr_if_not_older(rel, st);
    DirNode* d = tree_find(dir);
    if (!d) d = tree_ensure(dir, 0);
    auto r = d->entries.try_emplace(path_base(rel));
    Entry& e = r.first->second;
    if (r.second) g_tree.entries++;
    e.attr.from(st);
    e.has_attr = true;
    e.attr_from = -1;
    e.is_dir = S_ISDIR(st.st_mode);
    e.dtype = (uint8_t)IFTODT(st.st_mode);
    if (r.second) touch(d); else touch_attr(d);
}

// New attributes of a name the tree has (after a write, chmod, truncate, ...). Never adds
// the name: a rename or unlink may have raced with the caller (FUSE sends RELEASE after
// close() returned, so a program can rename the file before we see it).
static void cache_update(const std::string& rel, const struct stat& st, const PathSnap& s) {
    if (rel.empty() || !caching_for(rel)) return;
    std::unique_lock<std::shared_mutex> l(g_tree.mu);
    if (!tree_snap_ok(path_dir(rel), s, true)) return attr_if_not_older(rel, st);
    DirNode* d = tree_find(path_dir(rel));
    if (!d) return;
    auto it = d->entries.find(path_base(rel));
    if (it == d->entries.end()) return;
    Entry& e = it->second;
    e.attr.from(st);
    e.has_attr = true;
    e.attr_from = -1;
    e.is_dir = S_ISDIR(st.st_mode);
    e.dtype = (uint8_t)IFTODT(st.st_mode);
    touch_attr(d);
}

// Our own change through shfs removed a name (s: before the unlink). If the folder changed
// meanwhile (the name back already, from somewhere else), fanotify sorts it out.
static void cache_removed(const std::string& rel, const PathSnap& s) {
    if (rel.empty()) return;
    std::unique_lock<std::shared_mutex> l(g_tree.mu);
    DirNode* d = tree_find(path_dir(rel));
    if (!d) { g_untraced++; return; }
    if (!tree_snap_ok(path_dir(rel), s, false)) { touch(d); return; }
    auto it = d->entries.find(path_base(rel));
    if (it == d->entries.end()) { touch(d); return; }
    if (__builtin_popcountll(it->second.mask) > 1) {
        d->pt_complete = false;              // shfs may have removed only one copy
        touch(d);
        return;
    }
    tree_erase(d, path_base(rel));
}

static void cache_xattrs_unknown(const std::string& rel) {
    if (rel.empty()) return;
    std::unique_lock<std::shared_mutex> l(g_tree.mu);
    DirNode* d = tree_find(path_dir(rel));
    if (!d) { g_untraced++; return; }
    touch_attr(d);
    auto it = d->entries.find(path_base(rel));
    if (it != d->entries.end()) it->second.xattrs.reset();
}

// Our own rename through shfs (s1, s2: before it). If either folder changed meanwhile,
// the tree is left to fanotify.
static void cache_renamed(const std::string& from, const std::string& to, bool exchange,
                          const PathSnap& s1, const PathSnap& s2) {
    std::unique_lock<std::shared_mutex> l(g_tree.mu);
    DirNode* d1 = tree_find(path_dir(from));
    DirNode* d2 = tree_find(path_dir(to));
    if (!d1 || !d2) g_untraced++;
    bool ok = tree_snap_ok(path_dir(from), s1, false) && tree_snap_ok(path_dir(to), s2, false);
    if (exchange || !ok) {
        for (auto& p : {std::make_pair(d1, path_base(from)), std::make_pair(d2, path_base(to))})
            if (p.first) {
                touch(p.first);
                if (exchange) { tree_erase(p.first, p.second); p.first->pt_complete = false; }
            }
        return;
    }
    // fanotify may have applied this rename already (MOVED_FROM/TO read before we got
    // here): then the source is gone and the target is in place - leave it as it is
    auto nh = d1 ? d1->entries.extract(path_base(from)) : decltype(d1->entries.extract(""))();
    if (d1) touch(d1);
    if (nh.empty()) {
        if (d2) { touch(d2); if (!d2->entries.count(path_base(to))) d2->pt_complete = false; }
        return;
    }
    if (d2) tree_erase(d2, path_base(to));
    if (!d2) { tree_count_add(nh.mapped(), -1); return; }
    nh.key() = path_base(to);
    auto ins = d2->entries.insert(std::move(nh));
    Entry& e = ins.position->second;
    if (e.dir) { e.dir->parent = d2; e.dir->name = &ins.position->first; }
    touch(d2);
}

// ---------------------------------------------------------------------------
// Operations
// ---------------------------------------------------------------------------
static void op_init(void*, struct fuse_conn_info* conn) {
    for (auto cap : {FUSE_CAP_SPLICE_READ, FUSE_CAP_SPLICE_WRITE, FUSE_CAP_SPLICE_MOVE,
                     FUSE_CAP_READDIRPLUS, FUSE_CAP_READDIRPLUS_AUTO, FUSE_CAP_PARALLEL_DIROPS,
                     FUSE_CAP_EXPORT_SUPPORT, FUSE_CAP_ATOMIC_O_TRUNC, FUSE_CAP_ASYNC_DIO,
                     FUSE_CAP_IOCTL_DIR})
        fuse_set_feature_flag(conn, cap);
    fuse_unset_feature_flag(conn, FUSE_CAP_WRITEBACK_CACHE);
    // no POSIX ACL evaluation in the kernel: like shfs, mode bits only
    if (fuse_set_feature_flag(conn, FUSE_CAP_PASSTHROUGH)) {
        g_passthrough = true;
        conn->max_backing_stack_depth = FUSE_BACKING_STACKED_UNDER;
    }
    conn->max_write = 1 << 20;
    log_info(std::string("File data: ") + (g_passthrough ? "kernel passthrough" : "through unwaked (kernel without FUSE passthrough)") +
             (g_cfg.direct_reads ? ", reads of files on one known disk go to that disk directly" : ", all through shfs"));
}

static void op_lookup(fuse_req_t req, fuse_ino_t parent, const char* name) {
    std::string prel;
    if (!path_of(parent, prel)) return (void)fuse_reply_err(req, ENOENT);
    if (!strcmp(name, ".") || !strcmp(name, "..")) {     // NFS export
        fuse_ino_t target = parent;
        std::string rel = prel;
        if (!strcmp(name, "..")) {
            std::lock_guard<std::mutex> l(_nmu);
            target = parent == FUSE_ROOT_ID ? FUSE_ROOT_ID : _nodes[parent].parent;
            rel = path_dir(prel);
        }
        struct stat st;
        if (fstatat(g_shfs_fd, rp(rel), &st, AT_SYMLINK_NOFOLLOW) != 0) return (void)fuse_reply_err(req, errno);
        {
            std::lock_guard<std::mutex> l(_nmu);
            _nodes[target].nlookup++;
        }
        struct fuse_entry_param e = {};
        e.ino = target;
        e.attr = st;
        e.attr.st_ino = target;
        e.attr_timeout = ATTR_TIMEOUT;
        e.entry_timeout = ENTRY_TIMEOUT;
        if (fuse_reply_entry(req, &e) != 0) node_forget(target, 1);
        return;
    }
    auto rel = join_path(prel, name);
    Attr a;
    int c = cache_get(rel, a);
    if (c == 1) {
        g_stats.lookup_hit++;
        struct stat st;
        a.to(st, 0);
        return reply_entry(req, parent, name, st);
    }
    if (c == 0) { g_stats.lookup_neg++; return reply_negative(req); }
    g_stats.lookup_miss++;
    auto v = via(rel);
    note_via("lookup", rel, v);
    if (caching_for(rel)) log_debug("lookup miss " + rel + by());   // shares not in RAM: no line per request
    auto snap = tree_snap(prel);
    struct stat st;
    int r = fstatat(v.fd, rel.c_str(), &st, AT_SYMLINK_NOFOLLOW);
    if (r != 0 && errno == ENOENT) {
        // a folder above was renamed meanwhile: the old path is gone, ask again by the new one
        std::string p2;
        if (path_of(parent, p2) && p2 != prel) {
            prel = p2;
            rel = join_path(prel, name);
            v = via(rel);
            snap = tree_snap(prel);
            r = fstatat(v.fd, rel.c_str(), &st, AT_SYMLINK_NOFOLLOW);
        }
    }
    if (r != 0) {
        if (errno == ENOENT) return reply_negative(req);
        return (void)fuse_reply_err(req, errno);
    }
    test_pause("lookup");
    cache_put(rel, st, snap);
    reply_entry(req, parent, name, st);
}

static void op_forget(fuse_req_t req, fuse_ino_t ino, uint64_t n) {
    node_forget(ino, n);
    fuse_reply_none(req);
}

static void op_forget_multi(fuse_req_t req, size_t count, struct fuse_forget_data* f) {
    for (size_t i = 0; i < count; i++) node_forget(f[i].ino, f[i].nlookup);
    fuse_reply_none(req);
}

struct Handle {
    int  fd = -1;
    int  backing_id = 0;
    bool write = false;
    fuse_ino_t ino = 0;
    std::atomic<Mask> disks{0};   // the disks holding the file, once asked for (fi_disks)
};

// fi->fh is an id into these tables, not a pointer: after an in-place upgrade the
// kernel hands the new unwaked the values the old one gave out.
struct DirHandle;
static std::shared_mutex _hmu;
static std::unordered_map<uint64_t, Handle*> _handles;
static std::unordered_map<uint64_t, DirHandle*> _dhandles;
static uint64_t _next_fh = 1;

template <class T> static uint64_t fh_add(std::unordered_map<uint64_t, T*>& m, T* h) {
    std::unique_lock<std::shared_mutex> l(_hmu);
    uint64_t id = _next_fh++;
    m[id] = h;
    return id;
}
template <class T> static T* fh_get(std::unordered_map<uint64_t, T*>& m, const struct fuse_file_info* fi) {
    if (!fi || !fi->fh) return nullptr;
    std::shared_lock<std::shared_mutex> l(_hmu);
    auto it = m.find(fi->fh);
    return it == m.end() ? nullptr : it->second;
}
template <class T> static T* fh_take(std::unordered_map<uint64_t, T*>& m, uint64_t id) {
    std::unique_lock<std::shared_mutex> l(_hmu);
    auto it = m.find(id);
    if (it == m.end()) return nullptr;
    T* h = it->second;
    m.erase(it);
    return h;
}
static Handle* H(const struct fuse_file_info* fi) { return fh_get(_handles, fi); }
static int fd_of(const struct fuse_file_info* fi) { auto h = H(fi); return h ? h->fd : -1; }

static void op_getattr(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info* fi) {
    struct stat st;
    int fd = node_wfd(ino);          // being written: the file itself knows best
    if (fd < 0) fd = fd_of(fi);
    if (fd >= 0) {
        if (fstat(fd, &st) != 0) return (void)fuse_reply_err(req, errno);
    } else {
        std::string rel;
        if (!path_of(ino, rel)) return (void)fuse_reply_err(req, ENOENT);
        Attr a;
        if (cache_get(rel, a) == 1) {
            g_stats.getattr_hit++;
            a.to(st, ino);
            return (void)fuse_reply_attr(req, &st, ATTR_TIMEOUT);
        }
        auto v = via(rel);
        if (!rel.empty()) { g_stats.getattr_miss++; note_via("getattr", rel, v); }
        auto snap = tree_snap(path_dir(rel));
        int r = fstatat(v.fd, rp(rel), &st, AT_SYMLINK_NOFOLLOW);
        std::string rel2;
        if (r != 0 && errno == ENOENT && path_of(ino, rel2) && rel2 != rel) {   // a folder above was renamed
            rel = rel2;
            v = via(rel);
            snap = tree_snap(path_dir(rel));
            r = fstatat(v.fd, rp(rel), &st, AT_SYMLINK_NOFOLLOW);
        }
        if (r != 0) return (void)fuse_reply_err(req, errno);
        test_pause("getattr");
        cache_put(rel, st, snap);
    }
    st.st_ino = ino;
    fuse_reply_attr(req, &st, ATTR_TIMEOUT);
}

// The disk an open file's fd is on, by the path the kernel has for it: -1 = opened through shfs.
// (Not by st_dev: a share on ZFS or btrfs can be a file system of its own.)
static int fd_branch(int fd) {
    char p[PATH_MAX];
    auto n = readlink(("/proc/self/fd/" + std::to_string(fd)).c_str(), p, sizeof p);
    if (n <= 0) return -1;
    std::string path(p, (size_t)n);
    for (size_t i = 0; i < g_branches.size() && i < (size_t)MAX_BRANCHES; i++)
        if (path.compare(0, g_branches[i]->root.size() + 1, g_branches[i]->root + "/") == 0) return (int)i;
    return -1;
}

static void op_setattr(fuse_req_t req, fuse_ino_t ino, struct stat* attr, int to_set, struct fuse_file_info* fi) {
    std::string rel;
    int fd = fd_of(fi);
    if (!path_of(ino, rel) && fd < 0) return (void)fuse_reply_err(req, ENOENT);
    bool changed = false;
    auto v = fd >= 0 ? via(rel) : change_via(rel, &changed);
    if (changed) {
        slot_disk("setattr (direct)", rel, bit(v.b));
        test_pause("change-direct");
    }
    auto snap = tree_snap(path_dir(rel));
    int r = 0;
  again:
    if (to_set & FUSE_SET_ATTR_MODE)
        r = fd >= 0 ? fchmod(fd, attr->st_mode) : fchmodat(v.fd, rp(rel), attr->st_mode, 0);
    if (!r && (to_set & (FUSE_SET_ATTR_UID | FUSE_SET_ATTR_GID))) {
        uid_t u = (to_set & FUSE_SET_ATTR_UID) ? attr->st_uid : (uid_t)-1;
        gid_t g = (to_set & FUSE_SET_ATTR_GID) ? attr->st_gid : (gid_t)-1;
        r = fd >= 0 ? fchown(fd, u, g) : fchownat(v.fd, rp(rel), u, g, AT_SYMLINK_NOFOLLOW);
    }
    if (!r && (to_set & FUSE_SET_ATTR_SIZE))
        r = fd >= 0 ? ftruncate(fd, attr->st_size) : truncate(via_path(v, rel).c_str(), attr->st_size);
    if (!r && (to_set & (FUSE_SET_ATTR_ATIME | FUSE_SET_ATTR_MTIME))) {
        struct timespec ts[2];
        ts[0].tv_nsec = ts[1].tv_nsec = UTIME_OMIT;
        if (to_set & FUSE_SET_ATTR_ATIME_NOW) ts[0].tv_nsec = UTIME_NOW;
        else if (to_set & FUSE_SET_ATTR_ATIME) ts[0] = attr->st_atim;
        if (to_set & FUSE_SET_ATTR_MTIME_NOW) ts[1].tv_nsec = UTIME_NOW;
        else if (to_set & FUSE_SET_ATTR_MTIME) ts[1] = attr->st_mtim;
        r = fd >= 0 ? futimens(fd, ts) : utimensat(v.fd, rp(rel), ts, AT_SYMLINK_NOFOLLOW);
    }
    if (r && changed && errno == ENOENT) {   // not on that disk after all: shfs knows
        log_debug("setattr " + rel + ": not on " + g_branches[v.b]->name + " after all - to shfs");
        changed = false;
        v = {g_shfs_fd, -1};
        r = 0;
        goto again;
    }
    if (r) return fail(req, "setattr", rel, errno);
    if (changed) g_stats.change_direct++;
    if (fd < 0) note_via("setattr", rel, v);
    else {      // an open file: where it was opened, not always shfs
        int b = fd_branch(fd);
        note_shfs("setattr", rel, {}, {}, b >= 0 ? bit(b) : 0);
    }
    struct stat st;
    if ((fd >= 0 ? fstat(fd, &st) : fstatat(v.fd, rp(rel), &st, AT_SYMLINK_NOFOLLOW)) != 0)
        return (void)fuse_reply_err(req, errno);
    cache_update(rel, st, snap);
    st.st_ino = ino;
    fuse_reply_attr(req, &st, ATTR_TIMEOUT);
}

static void op_readlink(fuse_req_t req, fuse_ino_t ino) {
    std::string rel;
    if (!path_of(ino, rel)) return (void)fuse_reply_err(req, ENOENT);
    struct stat ls;
    std::string target;
    if (shfs_link(rel, ls, &target)) return (void)fuse_reply_readlink(req, target.c_str());
    char buf[PATH_MAX + 1];
    // a share's own name: a link only as shfs shows it (an exclusive share), never the pool's folder
    auto v = rel.find('/') == std::string::npos ? Via{g_shfs_fd, -1} : via(rel);
    note_via("readlink", rel, v);
    auto n = readlinkat(v.fd, rp(rel), buf, sizeof buf - 1);
    if (n < 0) return (void)fuse_reply_err(req, errno);
    buf[n] = 0;
    fuse_reply_readlink(req, buf);
}

// after creating a name through shfs as root: give it to the caller, record it, reply
// A name came or went in folder dir through us: on the disk shfs changed it on, the folder's
// mtime and ctime changed. Re-read them now, before the reply, from the disk the folder's times
// are shown from (the first one holding it, as shfs does) - else they stayed old until the disk
// event's re-read, and a program comparing a folder's ctime before and after reading it (tar:
// "file changed as we read it") saw it change. Only while that disk spins: one that sleeps
// wasn't written, so its folder didn't change. Changes made around us: events.cpp.
static void parent_times_now(const std::string& dir) {
    if (dir.empty() || !caching_for(dir)) return;
    int b;
    {
        std::shared_lock<std::shared_mutex> l(g_tree.mu);
        DirNode* p = tree_find(path_dir(dir));
        if (!p) return;
        auto it = p->entries.find(path_base(dir));
        if (it == p->entries.end() || !it->second.mask) return;
        b = __builtin_ctzll(it->second.mask);
    }
    if (b >= (int)g_branches.size() || !g_branches[b]->up) return;
    struct stat st;
    if (lstat((g_branches[b]->root + "/" + dir).c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return;
    std::unique_lock<std::shared_mutex> l(g_tree.mu);
    DirNode* p = tree_find(path_dir(dir));
    if (!p) return;
    auto it = p->entries.find(path_base(dir));
    if (it == p->entries.end()) return;
    Entry& e = it->second;
    if (!attr_from_branch_wins(e, b) || stat_older(e, st)) return;
    e.attr.from(st);
    e.has_attr = true;
    e.attr_from = (int8_t)b;
    touch_attr(p);
}

static void created(fuse_req_t req, fuse_ino_t parent, const std::string& rel, const char* name, int fd,
                    const PathSnap& snap) {
    auto ctx = fuse_req_ctx(req);
    int r = fd >= 0 ? fchown(fd, ctx->uid, ctx->gid)
                    : fchownat(g_shfs_fd, rel.c_str(), ctx->uid, ctx->gid, AT_SYMLINK_NOFOLLOW);
    if (r != 0) log_warn("chown " + rel + ": " + strerror(errno));
    struct stat st;
    if ((fd >= 0 ? fstat(fd, &st) : fstatat(g_shfs_fd, rel.c_str(), &st, AT_SYMLINK_NOFOLLOW)) != 0) {
        fuse_reply_err(req, errno);
        return;
    }
    if (r == 0) { st.st_uid = ctx->uid; st.st_gid = ctx->gid; }   // even if shfs still shows the old owner
    test_pause("create");
    cache_put(rel, st, snap);
    parent_times_now(path_dir(rel));
    if (fd < 0) reply_entry(req, parent, name, st);
}

static void op_mknod(fuse_req_t req, fuse_ino_t parent, const char* name, mode_t mode, dev_t rdev) {
    std::string prel;
    if (!path_of(parent, prel)) return (void)fuse_reply_err(req, ENOENT);
    auto rel = join_path(prel, name);
    note_shfs("mknod", rel);
    auto snap = tree_snap(prel);
    if (mknodat(g_shfs_fd, rel.c_str(), mode, rdev) != 0) return (void)fuse_reply_err(req, errno);
    created(req, parent, rel, name, -1, snap);
}

static void op_mkdir(fuse_req_t req, fuse_ino_t parent, const char* name, mode_t mode) {
    std::string prel;
    if (!path_of(parent, prel)) return (void)fuse_reply_err(req, ENOENT);
    auto rel = join_path(prel, name);
    note_shfs("mkdir", rel);
    auto snap = tree_snap(prel);
    if (mkdirat(g_shfs_fd, rel.c_str(), mode) != 0) return fail(req, "mkdir", rel, errno);
    created(req, parent, rel, name, -1, snap);
}

static void op_symlink(fuse_req_t req, const char* link, fuse_ino_t parent, const char* name) {
    std::string prel;
    if (!path_of(parent, prel)) return (void)fuse_reply_err(req, ENOENT);
    auto rel = join_path(prel, name);
    note_shfs("symlink", rel);
    auto snap = tree_snap(prel);
    if (symlinkat(link, g_shfs_fd, rel.c_str()) != 0) return (void)fuse_reply_err(req, errno);
    created(req, parent, rel, name, -1, snap);
}

static void op_link(fuse_req_t req, fuse_ino_t ino, fuse_ino_t newparent, const char* newname) {
    std::string rel, prel;
    if (!path_of(ino, rel) || !path_of(newparent, prel)) return (void)fuse_reply_err(req, ENOENT);
    auto nrel = join_path(prel, newname);
    auto snap_new = tree_snap(prel), snap_old = tree_snap(path_dir(rel));
    int b = change_branch(rel), lr = -1;
    if (b >= 0 && target_on(nrel, b)) {
        slot_disk("link (direct)", rel, bit(b));
        lr = linkat(branch_fd(b), rel.c_str(), branch_fd(b), nrel.c_str(), 0);
        if (lr == 0) { note_shfs("link", rel, nrel, {}, bit(b)); g_stats.change_direct++; }
        else if (errno != ENOENT && errno != EXDEV) return (void)fuse_reply_err(req, errno);
    }
    int at = lr == 0 ? branch_fd(b) : g_shfs_fd;
    if (lr != 0) {
        note_shfs("link", rel, nrel);
        if (linkat(g_shfs_fd, rel.c_str(), g_shfs_fd, nrel.c_str(), 0) != 0) return (void)fuse_reply_err(req, errno);
    }
    struct stat st;
    if (fstatat(at, nrel.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) return (void)fuse_reply_err(req, errno);
    cache_put(nrel, st, snap_new);
    cache_update(rel, st, snap_old);                 // nlink changed
    parent_times_now(path_dir(nrel));
    // FUSE wants the existing inode back; the new name gets its own node on its next lookup
    {
        std::lock_guard<std::mutex> l(_nmu);
        _nodes[ino].nlookup++;
    }
    struct fuse_entry_param e = {};
    e.ino = ino;
    e.attr = st;
    e.attr.st_ino = ino;
    writer_attrs(ino, e.attr);
    e.attr_timeout = ATTR_TIMEOUT;
    e.entry_timeout = 0;
    if (fuse_reply_entry(req, &e) != 0) node_forget(ino, 1);
}

static void remove_name(fuse_req_t req, fuse_ino_t parent, const char* name, int flags) {
    std::string prel;
    if (!path_of(parent, prel)) return (void)fuse_reply_err(req, ENOENT);
    auto rel = join_path(prel, name);
    const char* op = flags ? "rmdir" : "unlink";
    auto snap = tree_snap(prel);
    int b = change_branch(rel), r = -1;
    if (b >= 0) {
        slot_disk(flags ? "rmdir (direct)" : "unlink (direct)", rel, bit(b));
        r = unlinkat(branch_fd(b), rel.c_str(), flags);
        if (r == 0) { note_shfs(op, rel, {}, {}, bit(b)); g_stats.change_direct++; }
        else if (errno != ENOENT) return fail(req, op, rel, errno);
    }
    if (r != 0) {
        note_shfs(op, rel);
        if (unlinkat(g_shfs_fd, rel.c_str(), flags) != 0) return fail(req, op, rel, errno);
    }
    test_pause("unlink");
    cache_removed(rel, snap);
    parent_times_now(prel);
    node_unlinked(parent, name);
    fuse_reply_err(req, 0);
}
static void op_unlink(fuse_req_t req, fuse_ino_t parent, const char* name) { remove_name(req, parent, name, 0); }
static void op_rmdir(fuse_req_t req, fuse_ino_t parent, const char* name) { remove_name(req, parent, name, AT_REMOVEDIR); }

// shfs takes no rename flags (RENAME_NOREPLACE etc.): it answers EINVAL - but only after the
// kernel has looked the new name up in it, on every disk. Once it has said so (to a plain
// RENAME_NOREPLACE, which every filesystem that takes flags accepts), we answer it ourselves.
static std::atomic<bool> _shfs_no_rename_flags{false};

static void op_rename(fuse_req_t req, fuse_ino_t parent, const char* name, fuse_ino_t newparent,
                      const char* newname, unsigned int flags) {
    std::string a, b;
    if (!path_of(parent, a) || !path_of(newparent, b)) return (void)fuse_reply_err(req, ENOENT);
    auto from = join_path(a, name), to = join_path(b, newname);
    if (flags && _shfs_no_rename_flags) {
        log_debug("rename " + from + " -> " + to + " flags " + std::to_string(flags) + ": EINVAL, as shfs answers");
        return (void)fuse_reply_err(req, EINVAL);
    }
    auto s1 = tree_snap(a), s2 = tree_snap(b);
    // flags (RENAME_NOREPLACE, RENAME_EXCHANGE): shfs's answer, as without us
    int db = flags ? -1 : change_branch(from), dr = -1;
    if (db >= 0 && target_on(to, db)) {
        slot_disk("rename (direct)", from, bit(db));
        dr = renameat(branch_fd(db), from.c_str(), branch_fd(db), to.c_str());
        if (dr == 0) { note_shfs("rename", from, to, {}, bit(db)); g_stats.change_direct++; }
        else if (errno != ENOENT && errno != EXDEV) return fail(req, "rename", from + " -> " + to, errno);
    }
    if (dr != 0) {
        note_shfs("rename", from, to);
        if (renameat2(g_shfs_fd, from.c_str(), g_shfs_fd, to.c_str(), flags) != 0) {
            int e = errno;
            // shfs rejects rename flags (RENAME_NOREPLACE etc.) with EINVAL, as it does without
            // us. Callers like Qt expect that and fall back to link+unlink, so it's not a warning.
            if (e == EINVAL && flags) {
                if (flags == RENAME_NOREPLACE && !_shfs_no_rename_flags.exchange(true))
                    log_info("shfs takes no rename flags: Unwake answers those itself from now on");
                log_debug("rename " + from + " -> " + to + " flags " + std::to_string(flags) + ": " + strerror(e));
                return (void)fuse_reply_err(req, e);
            }
            return fail(req, "rename", from + " -> " + to, e);
        }
    }
    test_pause("rename");
    cache_renamed(from, to, flags & RENAME_EXCHANGE, s1, s2);
    parent_times_now(a);
    if (b != a) parent_times_now(b);
    node_renamed(parent, name, newparent, newname, flags & RENAME_EXCHANGE);
    fuse_reply_err(req, 0);
}

// shfs's own ioctls on a folder. Unraid's mover hands each file to /usr/libexec/unraid/move, which
// opens /mnt/user and has shfs move the file: ioctl 0xe004e001 (read/write, 8196 bytes: an int, then
// the two paths, 4096 bytes each). Without this the ioctl reached us and got ENOTTY, and the mover
// moved nothing (issue #3). Passed byte for byte to the same folder in shfs; shfs moves the file
// between its branches itself, and the tree learns of it from the disks' events, as of any change
// made around us. Every other ioctl gets ENOTTY, as before.
static constexpr unsigned SHFS_IOC_TYPE = 0xe0;

// The kernel checks the other requests (default_permissions), not an ioctl: run as root, shfs
// would see root whoever sent it. So it runs as its caller, as it would reach shfs without
// Unwake: this thread's user and groups only (the raw calls, not glibc's, which change every
// thread), and back to root after. Its other groups come from /proc; if its process is gone,
// the user and main group alone: never more than the caller has.
namespace {
const std::vector<gid_t>& root_groups() {   // read while this thread is still root
    static const std::vector<gid_t> v = [] {
        int n = getgroups(0, nullptr);
        std::vector<gid_t> g(n > 0 ? n : 0);
        if (n > 0 && getgroups(n, g.data()) != n) g.clear();
        return g;
    }();
    return v;
}

struct AsCaller {
    bool ok = false;
    bool switched = false;
    explicit AsCaller(fuse_req_t req) {
        const fuse_ctx* c = fuse_req_ctx(req);
        if (c->uid == 0 && c->gid == 0) { ok = true; return; }   // root (the mover): nothing to switch
        std::vector<gid_t> g(32);
        int n = fuse_req_getgroups(req, (int)g.size(), g.data());
        if (n > (int)g.size()) { g.resize(n); n = fuse_req_getgroups(req, n, g.data()); }
        g.resize(n > 0 && n <= (int)g.size() ? n : 0);
        root_groups();
        switched = true;
        if (syscall(SYS_setgroups, g.size(), g.data()) != 0) return;
        setfsgid(c->gid);
        setfsuid(c->uid);
        ok = (uid_t)setfsuid((uid_t)-1) == c->uid && (gid_t)setfsgid((gid_t)-1) == c->gid;
    }
    ~AsCaller() {
        if (!switched) return;
        setfsuid(0);
        setfsgid(0);
        if (syscall(SYS_setgroups, root_groups().size(), root_groups().data()) != 0 ||
            setfsuid((uid_t)-1) != 0 || setfsgid((gid_t)-1) != 0) {
            log_err("ioctl: couldn't switch back to root after running as the caller; stopping");
            abort();   // a request thread must not go on as someone else
        }
    }
};
}

static void op_ioctl(fuse_req_t req, fuse_ino_t ino, unsigned int cmd, void* arg, struct fuse_file_info*,
                     unsigned flags, const void* in_buf, size_t in_bufsz, size_t out_bufsz) {
    if (flags & FUSE_IOCTL_COMPAT) return (void)fuse_reply_err(req, ENOSYS);
    if (_IOC_TYPE(cmd) != SHFS_IOC_TYPE || !(flags & FUSE_IOCTL_DIR)) return (void)fuse_reply_err(req, ENOTTY);
    std::string rel;
    if (!path_of(ino, rel)) return (void)fuse_reply_err(req, ENOENT);
    // restricted ioctl: the kernel copied _IOC_SIZE(cmd) bytes in (write) and takes as many back (read)
    std::vector<char> buf(std::max(in_bufsz, out_bufsz));
    if (in_bufsz) memcpy(buf.data(), in_buf, in_bufsz);
    char hex[16];
    snprintf(hex, sizeof hex, "0x%08x", cmd);
    std::string note = hex;
    if (cmd == 0xe004e001 && in_bufsz >= 8196)        // the move: name both paths
        note += " " + std::string(buf.data() + 4, strnlen(buf.data() + 4, 4096)) + " -> " +
                std::string(buf.data() + 4100, strnlen(buf.data() + 4100, 4096));
    note_shfs("ioctl", rel, "", note);
    int fd = open(proc_path(rel).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);   // g_shfs_fd is O_PATH: no ioctl on it
    if (fd < 0) return fail(req, "ioctl", rel, errno);
    int r, e;
    {
        AsCaller as(req);
        if (!as.ok) { r = -1; e = EPERM; }
        else { r = ioctl(fd, cmd, buf.empty() ? arg : buf.data()); e = errno; }
    }
    close(fd);
    if (r < 0) return fail(req, "ioctl", (rel.empty() ? "/" : rel) + " " + note, e);
    fuse_reply_ioctl(req, r, out_bufsz ? buf.data() : nullptr, out_bufsz);
}

// The disk a file can be opened on directly: the one shfs would open it on. shfs takes
// the first branch holding it, in its order (pools, then disk1, disk2, ... - the order of
// g_branches): that's the first one the tree knows it on, if every branch before that one
// is known not to have it. A file on the first pool needs nothing else known.
static int direct_branch(const std::string& rel) {
    if (!g_cfg.direct_reads || rel.empty() || !caching_for(rel) || !g_tree.per_branch) return -1;
    std::shared_lock<std::shared_mutex> l(g_tree.mu);
    DirNode* d = tree_find(path_dir(rel));
    if (!d) return -1;
    auto it = d->entries.find(path_base(rel));
    if (it == d->entries.end() || !it->second.mask || it->second.is_dir) return -1;
    for (size_t i = 0; i < g_branches.size() && i < (size_t)MAX_BRANCHES; i++) {
        Mask b = bit((int)i);
        if (it->second.mask & b) return (int)i;
        if (!tree_known_on(d, b)) return -1;     // might hold it, and come first
    }
    return -1;
}

// The disks an open file's requests (read, write, flush, ...) can reach: those holding its name
static Mask fi_disks(struct fuse_file_info* fi, fuse_ino_t& ino) {
    Handle* h = fh_get(_handles, fi);
    if (!h) return 0;
    ino = h->ino;
    Mask m = h->disks;
    if (!m) {
        std::string rel;
        if (h->ino == FUSE_ROOT_ID || path_of(h->ino, rel)) m = disks_of_dir(rel);
        h->disks = m;
    }
    return m;
}

static void opened(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info* fi, int fd, bool create,
                   const struct fuse_entry_param* e, bool own_reads = false) {
    auto h = new Handle;
    h->fd = fd;
    h->ino = ino;
    h->write = (fi->flags & O_ACCMODE) != O_RDONLY;
    if (g_passthrough) {
        int acc = fi->flags & O_ACCMODE;
        int id = node_backing_get(req, ino, fd, acc != O_WRONLY, acc != O_RDONLY);
        if (id == -EBUSY) {
            // the kernel takes only one backing file per inode, and this one can't write
            log_warn("Open for writing refused: the file is open elsewhere and could only be opened read-only (read-only file system or being executed): ino " + std::to_string(ino));
            close(fd);
            delete h;
            return (void)fuse_reply_err(req, EBUSY);
        }
        if (id > 0) { h->backing_id = id; fi->backing_id = id; }
        else {
            static std::atomic<int> warned{0};
            if (warned++ < 5) log_warn("Kernel passthrough refused a file (" + std::string(strerror(errno)) +
                                       ") - its data goes through unwaked");
        }
    }
    // direct_io overrides passthrough for reads and writes: they come to unwaked. Such an
    // open keeps its backing all the same - while a file has one, the kernel refuses (EIO)
    // every open of it without.
    if (own_reads || (!h->backing_id && (fi->flags & O_DIRECT))) fi->direct_io = 1;
    fi->fh = fh_add(_handles, h);
    if (h->write) node_wfd_add(ino, fd, true);
    int r = create ? fuse_reply_create(req, e, fi) : fuse_reply_open(req, fi);
    if (r != 0) {
        fh_take(_handles, fi->fh);
        if (h->write) node_wfd_add(ino, fd, false);
        if (h->backing_id) node_backing_put(req, ino);
        close(fd);
        delete h;
    }
}

// File servers that send file data with sendfile/splice: smbd (comm "smbd[<client>"),
// nfsd. A splice through kernel passthrough reads the backing file without a read event
// on it, so a tool watching the disks (Unspin) wouldn't see these reads. For their
// read-only opens, unwaked reads the file itself (direct_io), and those reads show.
static bool splice_server(pid_t tid) {
    static const char* const names[] = {"smbd", "nfsd"};
    std::string comm = proc_line("/proc/" + std::to_string(tid) + "/comm");
    for (auto n : names)
        if (comm.compare(0, strlen(n), n) == 0) return true;
    return false;
}

static void op_open(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info* fi) {
    std::string rel;
    if (!path_of(ino, rel)) return (void)fuse_reply_err(req, ENOENT);
    int flags = (fi->flags & ~(O_CREAT | O_EXCL | O_NOCTTY)) | O_CLOEXEC;
    int fd = -1, b = -1;
    if ((flags & O_ACCMODE) == O_RDONLY && !(flags & O_TRUNC)) {
        b = direct_branch(rel);
        if (b >= 0) {
            slot_disk("open (direct)", rel, bit(b));     // the open can wait for the disk to spin up
            test_pause("open-direct");
            fd = open((g_branches[b]->root + "/" + rel).c_str(), flags | O_NOFOLLOW);
            if (fd >= 0) g_stats.open_direct++;
        }
    }
    bool write = (flags & O_ACCMODE) != O_RDONLY || (flags & O_TRUNC);
    if (fd < 0 && write && (b = change_branch(rel)) >= 0 && via(rel).b < 0) {   // CHANGE_PATH=existing
        slot_disk("open (write, direct)", rel, bit(b));
        fd = open((g_branches[b]->root + "/" + rel).c_str(), flags | O_NOFOLLOW);
        if (fd >= 0) { g_stats.change_direct++; note_shfs("open (write)", rel, {}, {}, bit(b)); }
        else if (errno != ENOENT) return fail(req, "open", rel, errno);
    }
    if (fd < 0) {
        auto v = via(rel);     // an existing file: a pool-only share's pool can open it, also for writing
        note_via(write ? "open (write)" : "open", rel, v);
        auto snap = tree_snap(path_dir(rel));
        fd = openat(v.fd, rel.c_str(), flags);
        std::string rel2;
        if (fd < 0 && errno == ENOENT && path_of(ino, rel2) && rel2 != rel) {   // a folder above was renamed
            rel = rel2;
            v = via(rel);
            snap = tree_snap(path_dir(rel));
            fd = openat(v.fd, rel.c_str(), flags);
        }
        if (fd < 0) {
            int e = errno;
            if (e == ENOENT) cache_removed(rel, snap);   // shfs has it nowhere: the tree was wrong
            return fail(req, "open", rel, e);
        }
        g_stats.open_shfs++;
    } else if (!write) note_shfs("open (direct)", rel, {}, {}, bit(b));
    bool own = (flags & O_ACCMODE) == O_RDONLY && splice_server(fuse_req_ctx(req)->pid);
    opened(req, ino, fi, fd, false, nullptr, own);
}

static void op_create(fuse_req_t req, fuse_ino_t parent, const char* name, mode_t mode, struct fuse_file_info* fi) {
    std::string prel;
    if (!path_of(parent, prel)) return (void)fuse_reply_err(req, ENOENT);
    auto rel = join_path(prel, name);
    note_shfs("create", rel);
    auto snap = tree_snap(prel);
    int fd = openat(g_shfs_fd, rel.c_str(), (fi->flags & ~O_NOCTTY) | O_CREAT | O_CLOEXEC, mode);
    if (fd < 0) return fail(req, "create", rel, errno);
    auto ctx = fuse_req_ctx(req);
    bool owned = fchown(fd, ctx->uid, ctx->gid) == 0;
    if (!owned) log_warn("chown " + rel + ": " + strerror(errno));
    struct stat st;
    if (fstat(fd, &st) != 0) { int e = errno; close(fd); return (void)fuse_reply_err(req, e); }
    if (owned) { st.st_uid = ctx->uid; st.st_gid = ctx->gid; }
    test_pause("create");
    cache_put(rel, st, snap);
    parent_times_now(prel);
    struct fuse_entry_param e = {};
    e.ino = node_ref(parent, name);
    e.attr = st;
    e.attr.st_ino = e.ino;
    e.attr_timeout = ATTR_TIMEOUT;
    e.entry_timeout = ENTRY_TIMEOUT;
    g_stats.open_shfs++;
    opened(req, e.ino, fi, fd, true, &e);
}

static void op_read(fuse_req_t req, fuse_ino_t, size_t size, off_t off, struct fuse_file_info* fi) {
    struct fuse_bufvec buf = FUSE_BUFVEC_INIT(size);
    buf.buf[0].flags = (enum fuse_buf_flags)(FUSE_BUF_IS_FD | FUSE_BUF_FD_SEEK);
    buf.buf[0].fd = fd_of(fi);
    buf.buf[0].pos = off;
    fuse_reply_data(req, &buf, FUSE_BUF_SPLICE_MOVE);
}

static void op_write_buf(fuse_req_t req, fuse_ino_t, struct fuse_bufvec* in, off_t off, struct fuse_file_info* fi) {
    struct fuse_bufvec out = FUSE_BUFVEC_INIT(fuse_buf_size(in));
    out.buf[0].flags = (enum fuse_buf_flags)(FUSE_BUF_IS_FD | FUSE_BUF_FD_SEEK);
    out.buf[0].fd = fd_of(fi);
    out.buf[0].pos = off;
    auto r = fuse_buf_copy(&out, in, (enum fuse_buf_copy_flags)0);
    if (r < 0) fuse_reply_err(req, (int)-r);
    else fuse_reply_write(req, (size_t)r);
}

static void op_flush(fuse_req_t req, fuse_ino_t, struct fuse_file_info* fi) {
    int r = close(dup(fd_of(fi)));
    fuse_reply_err(req, r == 0 ? 0 : errno);
}

static void op_release(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info* fi) {
    auto h = fh_take(_handles, fi->fh);
    if (!h) return (void)fuse_reply_err(req, 0);
    if (h->write) {
        int sfd = node_wfd(ino);   // the backing file if any: what was written is there
        std::string rel;
        struct stat st;
        if (path_of(ino, rel)) {
            auto snap = tree_snap(path_dir(rel));
            if (fstat(sfd >= 0 ? sfd : h->fd, &st) == 0) {
                test_pause("release");     // tests: a rename overtakes this release
                cache_update(rel, st, snap);
            }
        }
        node_wfd_add(ino, h->fd, false);
    }
    if (h->backing_id) node_backing_put(req, ino);
    close(h->fd);
    delete h;
    fuse_reply_err(req, 0);
}

static void op_fsync(fuse_req_t req, fuse_ino_t, int datasync, struct fuse_file_info* fi) {
    int fd = fd_of(fi);
    fuse_reply_err(req, (datasync ? fdatasync(fd) : fsync(fd)) == 0 ? 0 : errno);
}

static void op_fallocate(fuse_req_t req, fuse_ino_t, int mode, off_t off, off_t len, struct fuse_file_info* fi) {
    fuse_reply_err(req, fallocate(fd_of(fi), mode, off, len) == 0 ? 0 : errno);
}

static void op_lseek(fuse_req_t req, fuse_ino_t, off_t off, int whence, struct fuse_file_info* fi) {
    off_t r = lseek(fd_of(fi), off, whence);
    if (r < 0) fuse_reply_err(req, errno);
    else fuse_reply_lseek(req, r);
}

static void op_copy_file_range(fuse_req_t req, fuse_ino_t, off_t off_in, struct fuse_file_info* fi_in,
                               fuse_ino_t, off_t off_out, struct fuse_file_info* fi_out, size_t len, int flags) {
    auto r = copy_file_range(fd_of(fi_in), &off_in, fd_of(fi_out), &off_out, len, flags);
    if (r < 0) fuse_reply_err(req, errno);
    else fuse_reply_write(req, (size_t)r);
}

// ---------------------------------------------------------------------------
// Directories: the listing is taken at opendir, from the tree when servable,
// otherwise from shfs (and then stored: born complete).
// ---------------------------------------------------------------------------
struct DEnt { std::string name; uint8_t dtype; Attr attr; bool has_attr; };
struct DirHandle { std::string rel; std::vector<DEnt> ents; };

static void op_opendir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info* fi) {
    std::string rel;
    if (!path_of(ino, rel)) return (void)fuse_reply_err(req, ENOENT);
    auto dh = new DirHandle;
    dh->rel = rel;
    dh->ents.push_back({".", DT_DIR, {}, false});
    dh->ents.push_back({"..", DT_DIR, {}, false});
    bool cache = caching_for(rel);
    bool hit = false;
    PathSnap snap;
    if (cache) {
        {
            std::shared_lock<std::shared_mutex> l(g_tree.mu);
            DirNode* d = tree_find(rel);
            if (d && tree_servable(d)) {
                hit = true;
                dh->ents.reserve(d->entries.size() + 2);
                for (auto& kv : d->entries)
                    dh->ents.push_back({kv.first, kv.second.dtype, kv.second.attr, kv.second.has_attr});
            }
        }
        if (!hit) snap = tree_snap(rel);    // the folder is made in the tree only if the listing holds
    }
    if (hit && rel.empty())
        for (size_t i = 2; i < dh->ents.size(); i++) {
            struct stat ls;
            if (!shfs_link(dh->ents[i].name, ls)) continue;
            dh->ents[i].dtype = DT_LNK;
            dh->ents[i].attr.from(ls);
            dh->ents[i].has_attr = true;
        }
    if (hit) { g_stats.readdir_hit++; log_debug("readdir hit " + (rel.empty() ? "/" : rel) + by()); }
    else {
        g_stats.readdir_miss++;
        auto v = via(rel);
        note_via("readdir", rel, v);
        if (rel.empty() || caching_for(rel)) log_debug("readdir miss " + (rel.empty() ? "/" : rel) + by());
        int fd = openat(v.fd, rp(rel), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        DIR* dp = fd >= 0 ? fdopendir(fd) : nullptr;
        if (!dp) {
            int e = errno;
            if (fd >= 0) close(fd);
            delete dh;
            return fail(req, "opendir", rel, e);
        }
        while (auto de = readdir(dp)) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            dh->ents.push_back({de->d_name, de->d_type, {}, false});
        }
        closedir(dp);
        test_pause("opendir");
        if (cache) {
            std::unique_lock<std::shared_mutex> l(g_tree.mu);
            DirNode* d = tree_snap_ok(rel, snap, false) ? tree_ensure(rel, 0) : nullptr;
            if (d) {
                std::unordered_map<std::string, const DEnt*> now;
                for (size_t i = 2; i < dh->ents.size(); i++) now[dh->ents[i].name] = &dh->ents[i];
                std::vector<std::string> gone;
                for (auto& kv : d->entries) if (!now.count(kv.first)) gone.push_back(kv.first);
                for (auto& n : gone) tree_erase(d, n);
                for (auto& kv : now) {
                    auto r = d->entries.try_emplace(kv.first);
                    Entry& e = r.first->second;
                    if (r.second) g_tree.entries++;
                    if ((!e.has_attr || r.second) && kv.second->dtype != DT_UNKNOWN) {
                        e.dtype = kv.second->dtype;
                        e.is_dir = kv.second->dtype == DT_DIR;
                    }
                }
                d->pt_complete = true;
                touch(d);
                // what the tree knows already, for readdirplus
                for (size_t i = 2; i < dh->ents.size(); i++) {
                    auto& e = d->entries[dh->ents[i].name];
                    if (e.has_attr) { dh->ents[i].attr = e.attr; dh->ents[i].has_attr = true; }
                }
            }
        }
    }
    fi->fh = fh_add(_dhandles, dh);
    fi->cache_readdir = 0;
    if (fuse_reply_open(req, fi) != 0) delete fh_take(_dhandles, fi->fh);
}

static void do_readdir(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off, struct fuse_file_info* fi, bool plus) {
    auto dh = fh_get(_dhandles, fi);
    if (!dh) return (void)fuse_reply_err(req, EBADF);
    std::vector<char> buf(size);
    size_t pos = 0;
    for (size_t i = (size_t)off; i < dh->ents.size(); i++) {
        auto& de = dh->ents[i];
        size_t n;
        bool dot = de.name == "." || de.name == "..";
        if (!plus) {
            struct stat st = {};
            st.st_ino = FUSE_UNKNOWN_INO;
            st.st_mode = DTTOIF(de.dtype);
            n = fuse_add_direntry(req, buf.data() + pos, size - pos, de.name.c_str(), &st, (off_t)(i + 1));
            if (n > size - pos) break;
        } else {
            struct fuse_entry_param e = {};
            if (dot) {
                e.attr.st_ino = FUSE_UNKNOWN_INO;
                e.attr.st_mode = S_IFDIR;
            } else {
                auto rel = join_path(dh->rel, de.name);
                Attr fresh;
                if (de.has_attr && S_ISREG(de.attr.mode) && de.attr.nlink > 1 && cache_get(rel, fresh) == 1)
                    de.attr = fresh;   // hard links: see cache_get
                if (!de.has_attr) {
                    struct stat st;
                    auto snap = tree_snap(dh->rel);
                    auto v = via(rel);
                    note_via("getattr", rel, v);
                    if (fstatat(v.fd, rel.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) continue;   // gone
                    cache_put(rel, st, snap);
                    de.attr.from(st);
                    de.has_attr = true;
                }
                e.ino = node_ref(ino, de.name);
                de.attr.to(e.attr, e.ino);
                writer_attrs(e.ino, e.attr);
                e.attr_timeout = ATTR_TIMEOUT;
                e.entry_timeout = ENTRY_TIMEOUT;
            }
            n = fuse_add_direntry_plus(req, buf.data() + pos, size - pos, de.name.c_str(), &e, (off_t)(i + 1));
            if (n > size - pos) {
                if (e.ino) node_forget(e.ino, 1);
                break;
            }
        }
        pos += n;
    }
    fuse_reply_buf(req, buf.data(), pos);
}
static void op_readdir(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off, struct fuse_file_info* fi) {
    do_readdir(req, ino, size, off, fi, false);
}
static void op_readdirplus(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off, struct fuse_file_info* fi) {
    do_readdir(req, ino, size, off, fi, true);
}
static void op_releasedir(fuse_req_t req, fuse_ino_t, struct fuse_file_info* fi) {
    delete fh_take(_dhandles, fi->fh);
    fuse_reply_err(req, 0);
}
static void op_fsyncdir(fuse_req_t req, fuse_ino_t, int, struct fuse_file_info*) { fuse_reply_err(req, 0); }

// shfs reports the free space of the share a path is in (its pool or disks), the whole
// array only for /mnt/user itself. Asked at the share, not the full path: a deep path would
// make shfs look up every level, which Unwake otherwise answers from RAM. Not noted: apps
// poll this every few seconds, and the disks' counters are in RAM.
static void op_statfs(fuse_req_t req, fuse_ino_t ino) {
    std::string rel;
    if (!path_of(ino, rel)) return (void)fuse_reply_err(req, ENOENT);
    auto share = rel.substr(0, rel.find('/'));
    struct statvfs s;
    // not recorded: emhttpd asks for every share every second while the web UI is open, and
    // shfs answers from the disks' statfs (the disks the share may use), without lookups
    int r = share.empty() ? fstatvfs(g_shfs_fd, &s) : statvfs(proc_path(share).c_str(), &s);
    if (r != 0) return (void)fuse_reply_err(req, errno);
    fuse_reply_statfs(req, &s);
}

// ---------------------------------------------------------------------------
// Extended attributes: Samba reads them for every file it lists. A file's
// whole set is cached on first use (it's small for almost every file).
// ---------------------------------------------------------------------------
// the xattrs of rel, from the tree or read through shfs (and kept)
static int xattrs_of(const std::string& rel, Xattrs& out) {
    if (!rel.empty() && caching_for(rel)) {
        std::shared_lock<std::shared_mutex> l(g_tree.mu);
        DirNode* d = tree_find(path_dir(rel));
        if (d) {
            auto it = d->entries.find(path_base(rel));
            if (it != d->entries.end() && it->second.xattrs) {
                out = *it->second.xattrs;
                g_stats.xattr_hit++;
                return 0;
            }
        }
    }
    g_stats.xattr_miss++;
    bool sole;
    auto v = xattr_via(rel, sole);
    note_xattr("xattr", rel, v, sole);
    auto snap = tree_snap(path_dir(rel));
    int err = 0;
    auto xs = read_xattrs(via_path(v, rel), &err);
    if (err) return err;
    if (!xs) {      // too big to keep: read them for this caller only
        out.clear();
        auto p = via_path(v, rel);
        std::vector<char> names(XATTR_BUF);
        ssize_t n = llistxattr(p.c_str(), names.data(), names.size());
        if (n < 0) return errno;
        for (ssize_t i = 0; i < n;) {
            std::string name(&names[(size_t)i]);
            i += (ssize_t)name.size() + 1;
            std::vector<char> v(XATTR_BUF);
            ssize_t m = lgetxattr(p.c_str(), name.c_str(), v.data(), v.size());
            if (m >= 0) out.emplace_back(name, std::string(v.data(), (size_t)m));
        }
        return 0;
    }
    out = *xs;
    if (rel.empty() || !caching_for(rel)) return 0;
    std::unique_lock<std::shared_mutex> l(g_tree.mu);
    if (!tree_snap_ok(path_dir(rel), snap, true)) return 0;
    DirNode* d = tree_find(path_dir(rel));
    if (!d) return 0;
    auto it = d->entries.find(path_base(rel));
    if (it != d->entries.end()) { it->second.xattrs = xs; touch_attr(d); }
    return 0;
}

// shfs's system.LOCATION (first disk holding a path) and system.LOCATIONS (all of
// them, comma separated, shfs order: pools, then disk1, disk2, ...), answered from
// the tree when every branch's slice of the parent is known. The File Manager asks
// for this on every entry it lists; through shfs, that looks at the disks.
static bool location_from_tree(const std::string& rel, bool all, std::string& out) {
    // a share's own entry in the root is kept current even for shares passed to shfs
    bool top = rel.find('/') == std::string::npos;
    if (!rel.empty() && g_caching && !top && !caching_for(rel)) {
        auto v = via(rel);     // a pool-only share with nothing on the array: all of it is on that pool
        if (v.b < 0) return false;
        struct stat st;
        if (fstatat(v.fd, rel.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) return false;
        out = g_branches[v.b]->name;
        return true;
    }
    if (rel.empty() || !g_caching || (!top && !caching_for(rel)) || !g_tree.per_branch) return false;
    std::shared_lock<std::shared_mutex> l(g_tree.mu);
    DirNode* d = tree_find(path_dir(rel));
    if (!d) return false;
    bool complete = d == &g_tree.root ? (d->known & g_tree.all) == g_tree.all : tree_all_known(d);
    if (!complete) return false;
    auto it = d->entries.find(path_base(rel));
    if (it == d->entries.end() || !it->second.mask) return false;
    out.clear();
    for (size_t i = 0; i < g_branches.size() && i < (size_t)MAX_BRANCHES; i++) {
        if (!(it->second.mask & bit((int)i))) continue;
        if (!out.empty()) out += ',';
        out += g_branches[i]->name;
        if (!all) break;
    }
    return true;
}

static void op_getxattr(fuse_req_t req, fuse_ino_t ino, const char* name, size_t size) {
    std::string rel;
    if (!path_of(ino, rel)) return (void)fuse_reply_err(req, ENOENT);
    bool loc1 = !strcmp(name, "system.LOCATION"), locs = !strcmp(name, "system.LOCATIONS");
    std::string loc;
    if ((loc1 || locs) && location_from_tree(rel, locs, loc)) {
        g_stats.xattr_hit++;
        if (!size) return (void)fuse_reply_xattr(req, loc.size());
        if (size < loc.size()) return (void)fuse_reply_err(req, ERANGE);
        return (void)fuse_reply_buf(req, loc.data(), loc.size());
    }
    // Straight to shfs: the root of /mnt/user, and every system.* attribute but the POSIX
    // ACLs. shfs computes some of these on request without listing them (system.LOCATION,
    // system.LOCATIONS: the disks holding a file, used by the File Manager, the VM manager
    // and moves). The ACLs are stored and listed like user.* ones, so the cached set
    // answers them; Samba asks for system.posix_acl_default of every folder it lists.
    bool acl = !strcmp(name, "system.posix_acl_access") || !strcmp(name, "system.posix_acl_default");
    if (rel.empty() || (!acl && !strncmp(name, "system.", 7))) {
        if (!rel.empty()) note_shfs("xattr", rel, {}, name);
        std::vector<char> v(size ? size : 0);
        auto p = proc_path(rel);
        ssize_t n = rel.empty() ? getxattr(p.c_str(), name, size ? v.data() : nullptr, size)
                                : lgetxattr(p.c_str(), name, size ? v.data() : nullptr, size);
        if (n < 0) return (void)fuse_reply_err(req, errno);
        return size ? (void)fuse_reply_buf(req, v.data(), (size_t)n) : (void)fuse_reply_xattr(req, (size_t)n);
    }
    Xattrs xs;
    if (int e = xattrs_of(rel, xs)) return (void)fuse_reply_err(req, e);
    for (auto& x : xs) {
        if (x.first != name) continue;
        if (!size) return (void)fuse_reply_xattr(req, x.second.size());
        if (size < x.second.size()) return (void)fuse_reply_err(req, ERANGE);
        return (void)fuse_reply_buf(req, x.second.data(), x.second.size());
    }
    fuse_reply_err(req, ENODATA);
}

static void op_listxattr(fuse_req_t req, fuse_ino_t ino, size_t size) {
    std::string rel;
    if (!path_of(ino, rel)) return (void)fuse_reply_err(req, ENOENT);
    std::string names;
    if (rel.empty()) {
        std::vector<char> v(XATTR_BUF);
        ssize_t n = listxattr(proc_path("").c_str(), v.data(), v.size());
        if (n < 0) return (void)fuse_reply_err(req, errno);
        names.assign(v.data(), (size_t)n);
    } else {
        Xattrs xs;
        if (int e = xattrs_of(rel, xs)) return (void)fuse_reply_err(req, e);
        for (auto& x : xs) { names += x.first; names += '\0'; }
    }
    if (!size) return (void)fuse_reply_xattr(req, names.size());
    if (size < names.size()) return (void)fuse_reply_err(req, ERANGE);
    fuse_reply_buf(req, names.data(), names.size());
}

static void op_setxattr(fuse_req_t req, fuse_ino_t ino, const char* name, const char* value, size_t size, int flags) {
    std::string rel;
    if (!path_of(ino, rel)) return (void)fuse_reply_err(req, ENOENT);
    bool sole;
    auto v = xattr_via(rel, sole);
    if (!rel.empty()) note_xattr("setxattr", rel, v, sole, name);
    test_pause("setxattr");     // tests: a request waiting for a disk, in the inflight list
    auto p = via_path(v, rel);
    int r = rel.empty() ? setxattr(p.c_str(), name, value, size, flags) : lsetxattr(p.c_str(), name, value, size, flags);
    cache_xattrs_unknown(rel);
    fuse_reply_err(req, r == 0 ? 0 : errno);
}

static void op_removexattr(fuse_req_t req, fuse_ino_t ino, const char* name) {
    std::string rel;
    if (!path_of(ino, rel)) return (void)fuse_reply_err(req, ENOENT);
    bool sole;
    auto v = xattr_via(rel, sole);
    if (!rel.empty()) note_xattr("removexattr", rel, v, sole, name);
    auto p = via_path(v, rel);
    int r = rel.empty() ? removexattr(p.c_str(), name) : lremovexattr(p.c_str(), name);
    cache_xattrs_unknown(rel);
    fuse_reply_err(req, r == 0 ? 0 : errno);
}

// ---------------------------------------------------------------------------
// The requests waiting for a disk, for Unspin: <inflight_path()>, rewritten when the set
// waiting 1 s or more changes, gone when there is none. Format (Unspin reads it):
//   unwake-inflight 1 <pid>
//   <caller tid>\t<start, epoch ms>\t<op>\t<route>\t<disk root or empty>\t<path below /mnt/user>
// route: "direct" - it can wake only the one disk it's on: sent straight there, or working
// on an open file; "shfs" - passed to shfs, which looks the path up on every disk with its
// folder and may wake any of them.
// disk: the one disk the request is for, if known (for shfs: the only disk holding the folder).
// ---------------------------------------------------------------------------
static constexpr int64_t INFLIGHT_MIN_MS = 1000;
static constexpr size_t INFLIGHT_MAX = 64;
static std::mutex _if_mu;
static std::condition_variable _if_cv;
static std::thread _if_thr;
static bool _if_stop = false;

static std::string inflight_path() {
    return g_cfg.branch_args.empty() ? std::string("/var/run/unwaked.inflight") : g_cfg.run_dir + "/unwaked.inflight";
}

static std::string inflight_list() {
    struct W { pid_t tid; int64_t start; const char* op; const char* note_op; fuse_ino_t ino; std::string rel, to; Mask mask; };
    std::vector<W> v;
    auto now = now_ms();
    for (size_t i = 0; i < SLOTS; i++) {
        if (!_slot_used[i]) continue;
        Slot& s = _slots[i];
        std::lock_guard<std::mutex> l(s.mu);
        if (s.busy && s.disk && now - s.start >= INFLIGHT_MIN_MS)
            v.push_back({s.tid, s.start, s.op, s.note_op, s.ino, s.rel, s.to, s.mask});
    }
    if (v.empty()) return {};
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.start < b.start; });
    if (v.size() > INFLIGHT_MAX) v.resize(INFLIGHT_MAX);
    std::string out;
    for (auto& w : v) {
        Mask m = w.mask;
        if (w.note_op) {
            if (!m) m = shfs_disks(w.note_op, w.rel, w.to);
        } else if (w.ino == FUSE_ROOT_ID || path_of(w.ino, w.rel)) {
            m = disks_of_dir(w.rel);             // an open file: the disk it is on
        }
        std::string disk;
        if (__builtin_popcountll(m) == 1) {
            size_t b = (size_t)__builtin_ctzll(m);
            if (b < g_branches.size()) disk = g_branches[b]->root;
        }
        const char* route = w.mask || !w.note_op ? "direct" : "shfs";
        std::string path = "/" + w.rel;
        for (auto& c : path) if (c == '\n' || c == '\r') c = ' ';
        out += std::to_string(w.tid) + "\t" + std::to_string(w.start) + "\t" + w.op + "\t" + route + "\t" + disk + "\t" + path + "\n";
    }
    return out;
}

// ---------------------------------------------------------------------------
// The requests that reached a sleeping disk, by FUSE request ID, for Unspin: its spin-up trace
// (kernel events fuse_request_send/_end, block_bio_queue) names the request whose I/O woke a
// disk by connection and ID ("req"), this list gives its path. <asleep_path()>, written at
// most every 500 ms while it changes, gone when empty. Format:
//   unwake-asleep 1 <pid>
//   <request ID>\t<caller tid>\t<start, epoch ms>\t<end, epoch ms; 0 while running>\t<op>\t<route>
//     \t<disk roots, comma-separated>\t<path below /mnt/user>[\t<second path: rename, link>]
// route as in the inflight list. disks: those asleep when the request was passed on (for shfs:
// every sleeping disk with the folder). An entry is made when the request is passed on, fast
// ones too; per disk the first ASLEEP_PER_DISK of a sleep are kept (the earliest explain the
// spin-up; later ones are refused), until ASLEEP_KEEP_MS after it is up. A disk that is seen
// asleep again drops the entries of its earlier sleep.
// ---------------------------------------------------------------------------
static constexpr size_t ASLEEP_PER_DISK = 4096;
static constexpr size_t ASLEEP_MAX = 65536;            // all disks together; later ones are refused
static constexpr int64_t ASLEEP_KEEP_MS = 120000;
struct Asleep {
    uint64_t unique; pid_t tid; int64_t start, end; const char* op; bool direct; Mask disks;
    std::string rel, to;
};
static std::mutex _as_mu;
static std::vector<Asleep> _asleep;    // oldest first
static size_t _as_n[64];               // entries per disk
static bool _as_changed = false;

static std::string asleep_path() {
    return g_cfg.branch_args.empty() ? std::string("/var/run/unwaked.asleep") : g_cfg.run_dir + "/unwaked.asleep";
}

static Mask down_disks() {
    Mask m = 0;
    for (size_t i = 0; i < g_branches.size() && i < 64; i++)
        if (!g_branches[i]->up) m |= bit((int)i);
    return m;
}

static void asleep_put(bool direct, Mask m, const std::string& rel, const std::string& to) {
    std::lock_guard<std::mutex> l(_as_mu);
    if (t_asleep) {       // passed on again (open: before and after): one entry, its first path
        for (auto it = _asleep.rbegin(); it != _asleep.rend(); ++it)
            if (it->unique == t_unique && it->tid == t_caller && it->end == 0) {
                for (Mask a = m & ~it->disks; a; a &= a - 1) _as_n[__builtin_ctzll(a)]++;
                it->disks |= m; _as_changed = true; return;
            }
    }
    bool room = false;
    for (Mask a = m; a; a &= a - 1) room |= _as_n[__builtin_ctzll(a)] < ASLEEP_PER_DISK;
    if (!room || _asleep.size() >= ASLEEP_MAX) return;
    for (Mask a = m; a; a &= a - 1) _as_n[__builtin_ctzll(a)]++;
    _asleep.push_back({t_unique, t_caller, t_start, 0, t_op, direct, m, rel, to});
    t_asleep = true;
    _as_changed = true;
}

// note_shfs, slot_disk: mask set - sent straight to that disk; 0 - to shfs
static void asleep_note(const char* note_op, Mask mask, const std::string& rel, const std::string& to) {
    if (!t_unique || !t_op) return;
    Mask down = down_disks();
    if (!down) return;
    Mask m = (mask ? mask : shfs_disks(note_op, rel, to)) & down;
    if (m) asleep_put(mask != 0, m, rel, to);
}

static void asleep_file(fuse_ino_t ino, Mask disks) {
    Mask m = disks & down_disks();
    std::string rel;
    if (m && (ino == FUSE_ROOT_ID || path_of(ino, rel))) asleep_put(true, m, rel, {});
}

static void asleep_done() {
    auto now = now_ms();
    std::lock_guard<std::mutex> l(_as_mu);
    for (auto it = _asleep.rbegin(); it != _asleep.rend(); ++it)
        if (it->unique == t_unique && it->tid == t_caller && it->end == 0) { it->end = std::max(now, it->start); _as_changed = true; break; }
    t_asleep = false;
}

// Drops what is no longer wanted; the file's body, or "" if unchanged since the last call
static std::string asleep_list(bool& changed) {
    static int64_t up_since[64] = {};    // when the disk was seen up; 0: asleep
    auto now = now_ms();
    Mask wanted = 0;                      // asleep, or up for less than ASLEEP_KEEP_MS
    Mask slept = 0;                       // seen asleep again: entries begun before up_since are old
    int64_t old_before[64] = {};
    for (size_t i = 0; i < g_branches.size() && i < 64; i++) {
        if (!g_branches[i]->up) {
            if (up_since[i]) { slept |= bit((int)i); old_before[i] = up_since[i]; }
            up_since[i] = 0;
        } else if (!up_since[i]) up_since[i] = now;
        if (!up_since[i] || now - up_since[i] < ASLEEP_KEEP_MS) wanted |= bit((int)i);
    }
    std::lock_guard<std::mutex> l(_as_mu);
    size_t j = 0, n = _asleep.size();
    for (size_t k = 0; k < n; k++) {
        auto& e = _asleep[k];
        if (e.end) {
            for (Mask m = e.disks & slept; m; m &= m - 1) {
                int d = __builtin_ctzll(m);
                if (e.start < old_before[d]) e.disks &= ~bit(d);
            }
            if (!(e.disks & wanted)) e.disks = 0;
        }
        if (!e.disks && e.end) continue;
        if (j != k) _asleep[j] = std::move(e);
        j++;
    }
    if (j != n) { _asleep.resize(j); _as_changed = true; }
    std::fill(std::begin(_as_n), std::end(_as_n), 0);
    for (auto& e : _asleep)
        for (Mask m = e.disks; m; m &= m - 1) _as_n[__builtin_ctzll(m)]++;
    changed = _as_changed;
    _as_changed = false;
    if (!changed) return {};
    auto clean = [](std::string p) { for (auto& c : p) if (c == '\n' || c == '\r' || c == '\t') c = ' '; return p; };
    std::string out;
    for (auto& e : _asleep) {
        std::string disks;
        for (Mask m = e.disks; m; m &= m - 1) {
            size_t b = (size_t)__builtin_ctzll(m);
            if (b < g_branches.size()) disks += (disks.empty() ? "" : ",") + g_branches[b]->root;
        }
        out += std::to_string(e.unique) + "\t" + std::to_string(e.tid) + "\t" + std::to_string(e.start) + "\t" +
               std::to_string(e.end) + "\t" + e.op + "\t" + (e.direct ? "direct" : "shfs") + "\t" + disks + "\t" +
               clean("/" + e.rel) + (e.to.empty() ? "" : "\t" + clean("/" + e.to)) + "\n";
    }
    return out;
}

// ours: the file names this process (a newer unwaked may own it after a hand-over)
static void run_file_remove(const std::string& p) {
    std::ifstream f(p);
    std::string tag, ver;
    long pid = 0;
    if (f >> tag >> ver >> pid && pid == (long)getpid()) unlink(p.c_str());
}

// whole or not at all for a reader; removed when empty
static void run_file_write(const std::string& p, const char* tag, const std::string& body) {
    if (body.empty()) return run_file_remove(p);
    auto pid = std::to_string(getpid());
    replace_file(p, p + ".tmp." + pid, std::string(tag) + " 1 " + pid + "\n" + body);
}

void inflight_start() {
    std::lock_guard<std::mutex> l(_if_mu);
    if (_if_thr.joinable()) return;
    _if_stop = false;
    _if_thr = std::thread([] {
        thread_name("uw-inflight");
        std::string last;
        bool listed = false;              // the asleep file is ours and there
        std::unique_lock<std::mutex> l(_if_mu);
        while (!_if_stop) {
            _if_cv.wait_for(l, std::chrono::milliseconds(500));
            if (_if_stop) break;
            l.unlock();
            auto body = inflight_list();
            if (body != last) {
                run_file_write(inflight_path(), "unwake-inflight", body);
                last = body;
            }
            bool changed;
            auto asleep = asleep_list(changed);
            if (changed) { run_file_write(asleep_path(), "unwake-asleep", asleep); listed = !asleep.empty(); }
            l.lock();
        }
        l.unlock();
        if (!last.empty()) run_file_remove(inflight_path());
        if (listed) run_file_remove(asleep_path());
    });
}

void inflight_stop() {
    {
        std::lock_guard<std::mutex> l(_if_mu);
        if (!_if_thr.joinable()) return;
        _if_stop = true;
    }
    _if_cv.notify_all();
    _if_thr.join();
}

const struct fuse_lowlevel_ops* fs_ops() {
    static struct fuse_lowlevel_ops ops = [] {
        struct fuse_lowlevel_ops o = {};
        // op: the name in the list of waiting requests (Unspin's names); file: works on an open file
#define OP(f, name, file) (Caller<op_##f>::op = name, Caller<op_##f>::on_file = file, o.f = Caller<op_##f>::call)
        o.init = op_init;
        OP(lookup, "lookup", false);
        o.forget = Caller<op_forget>::call;
        o.forget_multi = Caller<op_forget_multi>::call;
        OP(getattr, "getattr", false);
        OP(setattr, "setattr", false);
        OP(readlink, "readlink", false);
        OP(mknod, "mknod", false);
        OP(mkdir, "mkdir", false);
        OP(symlink, "symlink", false);
        OP(link, "link", false);
        OP(unlink, "unlink", false);
        OP(rmdir, "rmdir", false);
        OP(rename, "rename", false);
        OP(open, "open", false);
        OP(create, "create", false);
        OP(read, "read", true);
        OP(write_buf, "write", true);
        OP(flush, "flush", true);
        OP(release, "release", false);
        OP(fsync, "fsync", true);
        OP(fallocate, "fallocate", true);
        OP(lseek, "lseek", true);
        OP(copy_file_range, "copy_file_range", true);
        OP(opendir, "opendir", false);
        OP(readdir, "readdir", false);
        OP(readdirplus, "readdir", false);
        OP(releasedir, "releasedir", false);
        OP(fsyncdir, "fsync", false);
        OP(statfs, "statfs", false);
        OP(getxattr, "getxattr", false);
        OP(listxattr, "listxattr", false);
        OP(setxattr, "setxattr", false);
        OP(removexattr, "removexattr", false);
        OP(ioctl, "ioctl", false);
#undef OP
        return o;
    }();
    nodes_init();
    return &ops;
}

// ---------------------------------------------------------------------------
// In-place upgrade: what the kernel holds ids of (nodes, open files, open
// folders), plus counters and the recent shfs requests. Called while no request
// is in progress.
// ---------------------------------------------------------------------------
#include "handover.h"
#include <set>

void fs_handover_out(HoWriter& w) {
    w.u8(g_passthrough);
    w.u8(g_caching);
    {
        std::lock_guard<std::mutex> l(_nmu);
        w.u64(_next_ino);
        w.u64(_nodes.size());
        for (auto& kv : _nodes) {
            const Node& n = kv.second;
            w.u64(kv.first);
            w.u64(n.parent);
            w.str(n.name);
            w.u64(n.nlookup);
            w.u8(n.unlinked);
            w.u32((uint32_t)n.wfds.size());
            for (int f : n.wfds) w.fd(f);
            w.u32((uint32_t)n.backing_id);
            w.fd(n.backing_fd);
            w.u32(n.backing_refs);
            w.u8(n.backing_read);
            w.u8(n.backing_write);
        }
    }
    {
        std::shared_lock<std::shared_mutex> l(_hmu);
        w.u64(_next_fh);
        w.u64(_handles.size());
        for (auto& kv : _handles) {
            const Handle& h = *kv.second;
            w.u64(kv.first);
            w.fd(h.fd);
            w.u32((uint32_t)h.backing_id);
            w.u8(h.write);
            w.u64(h.ino);
        }
        w.u64(_dhandles.size());
        for (auto& kv : _dhandles) {
            const DirHandle& d = *kv.second;
            w.u64(kv.first);
            w.str(d.rel);
            w.u64(d.ents.size());
            for (auto& e : d.ents) {
                w.str(e.name);
                w.u8(e.dtype);
                w.u8(e.has_attr);
                if (e.has_attr) attr_out(w, e.attr);
            }
        }
    }
    for (auto* c : {&g_stats.lookup_hit, &g_stats.lookup_neg, &g_stats.lookup_miss, &g_stats.getattr_hit,
                    &g_stats.getattr_miss, &g_stats.readdir_hit, &g_stats.readdir_miss, &g_stats.xattr_hit,
                    &g_stats.xattr_miss, &g_stats.open_direct, &g_stats.open_shfs})
        w.u64(c->load());
    {
        std::lock_guard<std::mutex> l(_req_mu);
        w.u64(_reads.v.size() + _writes.v.size());
        for (auto* r : {&_reads, &_writes})
            for (auto& q : r->v) {   // oldest first
                w.i64(q.ms); w.str(q.op); w.str(q.rel); w.str(q.to); w.str(q.note); w.u64(q.mask);
            }
    }
}

// op names of shfs requests point at string literals; ones read back live here
static const char* intern_op(const std::string& s) {
    static std::mutex m;
    static std::set<std::string> pool;
    std::lock_guard<std::mutex> l(m);
    return pool.insert(s).first->c_str();
}

void fs_handover_in(HoReader& r) {
    g_passthrough = r.u8();
    g_caching = r.u8();
    {
        std::lock_guard<std::mutex> l(_nmu);
        _nodes.clear();
        _children.clear();
        _next_ino = r.u64();
        uint64_t n = r.u64();
        _nodes.reserve(n);
        for (uint64_t i = 0; i < n; i++) {
            fuse_ino_t ino = r.u64();
            Node nd;
            nd.parent = r.u64();
            nd.name = r.str();
            nd.nlookup = r.u64();
            nd.unlinked = r.u8();
            uint32_t k = r.u32();
            for (uint32_t j = 0; j < k; j++) nd.wfds.push_back(r.fd());
            nd.backing_id = (int)r.u32();
            nd.backing_fd = r.fd();
            nd.backing_refs = r.u32();
            nd.backing_read = r.u8();
            nd.backing_write = r.u8();
            if (ino != FUSE_ROOT_ID && !nd.unlinked) _children[ckey(nd.parent, nd.name)] = ino;
            _nodes[ino] = std::move(nd);
        }
        if (!_nodes.count(FUSE_ROOT_ID)) throw std::runtime_error("no root node");
    }
    {
        std::unique_lock<std::shared_mutex> l(_hmu);
        _handles.clear();
        _dhandles.clear();
        _next_fh = r.u64();
        uint64_t n = r.u64();
        for (uint64_t i = 0; i < n; i++) {
            uint64_t id = r.u64();
            auto h = new Handle;
            h->fd = r.fd();
            h->backing_id = (int)r.u32();
            h->write = r.u8();
            h->ino = r.u64();
            _handles[id] = h;
        }
        n = r.u64();
        for (uint64_t i = 0; i < n; i++) {
            uint64_t id = r.u64();
            auto d = new DirHandle;
            d->rel = r.str();
            uint64_t k = r.u64();
            d->ents.reserve(k);
            for (uint64_t j = 0; j < k; j++) {
                DEnt e;
                e.name = r.str();
                e.dtype = r.u8();
                e.has_attr = r.u8();
                if (e.has_attr) e.attr = attr_in(r);
                d->ents.push_back(std::move(e));
            }
            _dhandles[id] = d;
        }
    }
    for (auto* c : {&g_stats.lookup_hit, &g_stats.lookup_neg, &g_stats.lookup_miss, &g_stats.getattr_hit,
                    &g_stats.getattr_miss, &g_stats.readdir_hit, &g_stats.readdir_miss, &g_stats.xattr_hit,
                    &g_stats.xattr_miss, &g_stats.open_direct, &g_stats.open_shfs})
        c->store(r.u64());
    {
        std::lock_guard<std::mutex> l(_req_mu);
        for (auto* q : {&_reads, &_writes}) { q->v.clear(); q->lost = 0; }
        uint64_t n = r.u64();
        int64_t oldest = 0;
        for (uint64_t i = 0; i < n; i++) {
            ShfsReq q;
            q.ms = r.i64(); q.op = intern_op(r.str()); q.rel = r.str(); q.to = r.str(); q.note = r.str(); q.mask = r.u64();
            if (!oldest || q.ms < oldest) oldest = q.ms;
            (is_write(q.op) ? _writes : _reads).put(std::move(q));
        }
        // What the other side had pushed out isn't in the hand-over: a full one did, up to its oldest
        if (n == REQ_RING_OLD) _reads.lost = _writes.lost = oldest;
        for (auto* q : {&_reads, &_writes})
            if (!q->v.empty() && (long)q->v.size() >= q->cap) q->lost = std::max(q->lost, q->v.front().ms);
    }
}

// names the kernel currently holds an inode for (it forgets them under memory pressure)
size_t fs_node_count() {
    std::lock_guard<std::mutex> l(_nmu);
    return _nodes.size();
}

size_t fs_open_handles() {
    std::shared_lock<std::shared_mutex> l(_hmu);
    return _handles.size() + _dhandles.size();
}
