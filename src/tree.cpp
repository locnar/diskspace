#include "tree.h"

#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <sys/resource.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/sysmacros.h>
#endif
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>

NodePtr make_node(std::string_view name, NodeType type)
{
    const bool dir = type == NodeType::Dir;
    const size_t base = dir ? sizeof(DirNode) : sizeof(Node);
    void* mem = ::operator new(base + name.size() + 1);
    Node* n = dir ? static_cast<Node*>(new (mem) DirNode()) : new (mem) Node();
    n->type = type;
    char* dst = static_cast<char*>(mem) + base;
    std::memcpy(dst, name.data(), name.size());
    dst[name.size()] = '\0';
    return NodePtr(n);
}

void NodeDeleter::operator()(Node* n) const
{
    if (n->is_dir()) {
        DirNode* d = n->as_dir();
        d->~DirNode();
        ::operator delete(static_cast<void*>(d));
    } else {
        n->~Node();
        ::operator delete(static_cast<void*>(n));
    }
}

DirNode::~DirNode()
{
    // Iterative so that very deep trees cannot overflow the stack.
    std::vector<NodePtr> pending;
    for (auto& c : children)
        if (c && c->is_dir())
            pending.push_back(std::move(c));
    while (!pending.empty()) {
        NodePtr n = std::move(pending.back());
        pending.pop_back();
        for (auto& c : n->as_dir()->children)
            if (c && c->is_dir())
                pending.push_back(std::move(c));
    }
}

void Node::strip_to_basename()
{
    char* s = const_cast<char*>(name());
    const char* slash = std::strrchr(s, '/');
    if (!slash || slash[1] == '\0')
        return;
    std::memmove(s, slash + 1, std::strlen(slash + 1) + 1);
}

std::string join_path(const std::string& dir, std::string_view name)
{
    std::string out;
    out.reserve(dir.size() + name.size() + 1);
    out = dir;
    if (out.empty() || out.back() != '/')
        out += '/';
    out += name;
    return out;
}

std::string node_path(const Node* n)
{
    std::vector<const Node*> chain;
    for (; n; n = n->parent)
        chain.push_back(n);
    std::string path = chain.back()->name();
    for (auto it = chain.rbegin() + 1; it != chain.rend(); ++it) {
        if (path.empty() || path.back() != '/')
            path += '/';
        path += (*it)->name();
    }
    return path;
}

void recompute(DirNode* d)
{
    d->total_apparent = d->own_apparent;
    d->total_disk = d->own_disk;
    d->total_items = 1;
    d->newest_mtime = d->mtime;
    bool err = false;
    for (const auto& c : d->children) {
        d->total_apparent += c->size(true);
        d->total_disk += c->size(false);
        d->total_items += c->items();
        d->newest_mtime = std::max(d->newest_mtime, c->newest());
        err = err || c->read_error || c->sub_error;
    }
    d->sub_error = err;
}

void update_ancestors(DirNode* d)
{
    for (; d; d = d->parent)
        recompute(d);
}

void remove_child(DirNode* parent, const Node* child)
{
    std::erase_if(parent->children, [child](const NodePtr& c) { return c.get() == child; });
}

DirNode* splice_reuse(DirNode* root, DirPtr& reuse)
{
    for (auto& c : root->children) {
        if (!c->graft_slot)
            continue;
        reuse->strip_to_basename();
        reuse->parent = root;
        reuse->is_link = c->is_link;
        DirNode* d = reuse.get();
        c = std::move(reuse);
        return d;
    }
    return nullptr;
}

namespace {

bool is_dot_or_dotdot(const char* n) { return n[0] == '.' && (n[1] == 0 || (n[1] == '.' && n[2] == 0)); }

// Like open(), but also resolves paths longer than PATH_MAX, one component at a time.
int open_dir(const std::string& path, int flags)
{
    int fd = open(path.c_str(), flags);
    if (fd >= 0 || errno != ENAMETOOLONG)
        return fd;

    const int step = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
    fd = open(path[0] == '/' ? "/" : ".", step);
    size_t pos = 0;
    while (fd >= 0) {
        size_t start = path.find_first_not_of('/', pos);
        if (start == std::string::npos)
            break;
        size_t end = path.find('/', start);
        bool last = end == std::string::npos || path.find_first_not_of('/', end) == std::string::npos;
        int next = openat(fd, path.substr(start, end - start).c_str(), last ? flags : step);
        int saved = errno;
        close(fd);
        errno = saved;
        fd = next;
        if (last)
            break;
        pos = end;
    }
    return fd;
}

// main() turns off "dataless materialization" on macOS, so listing a directory
// whose contents exist only at a cloud provider fails with EDEADLK instead of
// blocking while the system fetches the listing over the network.
bool cloud_only_error(int err)
{
#ifdef __APPLE__
    return err == EDEADLK;
#else
    (void)err;
    return false;
#endif
}

std::string dir_error_text(int err)
{
    return cloud_only_error(err) ? "cloud-only folder, not on this machine; skipped" : std::strerror(err);
}

NodePtr make_entry(std::string_view name, const struct stat& st)
{
    NodeType type = S_ISDIR(st.st_mode) ? NodeType::Dir : S_ISREG(st.st_mode) ? NodeType::File : NodeType::Other;
    NodePtr n = make_node(name, type);
    n->own_apparent = st.st_size > 0 ? static_cast<uint64_t>(st.st_size) : 0;
    n->own_disk = static_cast<uint64_t>(st.st_blocks) * 512;
    n->mtime = st.st_mtime;
    n->hardlinked = !S_ISDIR(st.st_mode) && st.st_nlink > 1;
    if (n->is_dir()) {
        DirNode* d = n->as_dir();
        d->total_apparent = d->own_apparent;
        d->total_disk = d->own_disk;
        d->newest_mtime = d->mtime;
        d->dev = st.st_dev;
        d->ino = st.st_ino;
    }
    return n;
}

#ifdef __linux__
class DirReader {
public:
    DirReader(int fd, std::vector<char>& buf) : fd_(fd), buf_(buf) {}

    // Returns nullptr at the end of the directory or on error; see error().
    const char* next()
    {
        while (pos_ >= len_) {
            ssize_t n = getdents64(fd_, buf_.data(), buf_.size());
            if (n <= 0) {
                if (n < 0)
                    error_ = errno;
                return nullptr;
            }
            len_ = static_cast<size_t>(n);
            pos_ = 0;
        }
        const char* rec = buf_.data() + pos_;
        unsigned short reclen;
        std::memcpy(&reclen, rec + offsetof(struct dirent64, d_reclen), sizeof reclen);
        pos_ += reclen;
        return rec + offsetof(struct dirent64, d_name);
    }
    int error() const { return error_; }

private:
    int fd_;
    std::vector<char>& buf_;
    size_t pos_ = 0;
    size_t len_ = 0;
    int error_ = 0;
};
#else
class DirReader {
public:
    DirReader(int fd, std::vector<char>&)
    {
        int copy = dup(fd);
        if (copy >= 0)
            dir_ = fdopendir(copy);
        if (!dir_) {
            error_ = errno;
            if (copy >= 0)
                close(copy);
        }
    }
    ~DirReader()
    {
        if (dir_)
            closedir(dir_);
    }
    DirReader(const DirReader&) = delete;
    DirReader& operator=(const DirReader&) = delete;

    const char* next()
    {
        if (!dir_)
            return nullptr;
        errno = 0;
        struct dirent* e = readdir(dir_);
        if (!e) {
            error_ = errno;
            return nullptr;
        }
        return e->d_name;
    }
    int error() const { return error_; }

private:
    DIR* dir_ = nullptr;
    int error_ = 0;
};
#endif

struct DirFd {
    DirFd(int f, std::atomic<int>& count) : fd(f), held(count) { ++held; }
    ~DirFd()
    {
        close(fd);
        --held;
    }
    DirFd(const DirFd&) = delete;
    DirFd& operator=(const DirFd&) = delete;

    int fd;
    std::atomic<int>& held;
};

struct WorkItem {
    DirNode* dir;
    // For the scan root, the directory's own descriptor. Otherwise its parent's,
    // or null when the parent's was not kept and `path` must be opened instead.
    std::shared_ptr<DirFd> fd;
    bool own_fd;
    std::string path;
};

unsigned thread_count(unsigned requested)
{
    if (requested)
        return requested;
    return std::clamp(std::thread::hardware_concurrency(), 1u, 16u);
}

int fd_budget()
{
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0)
        return 256;
    rlim_t cur = rl.rlim_cur == RLIM_INFINITY ? 1 << 20 : std::min<rlim_t>(rl.rlim_cur, 1 << 20);
    return static_cast<int>(cur > 256 ? cur - 128 : cur / 2);
}

bool contains_dir(const DirNode* top, DirKey key)
{
    std::vector<const DirNode*> stack{top};
    while (!stack.empty()) {
        const DirNode* d = stack.back();
        stack.pop_back();
        if (d->dev == key.first && d->ino == key.second)
            return true;
        for (const auto& c : d->children)
            if (c->is_dir())
                stack.push_back(c->as_dir());
    }
    return false;
}

// Totals are computed once all workers are done: children before parents.
void finalize(DirNode* root)
{
    std::vector<DirNode*> order;
    std::vector<DirNode*> stack{root};
    while (!stack.empty()) {
        DirNode* d = stack.back();
        stack.pop_back();
        order.push_back(d);
        for (const auto& c : d->children)
            if (c->is_dir() && !c->as_dir()->children.empty())
                stack.push_back(c->as_dir());
    }
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
        std::erase_if((*it)->children, [](const NodePtr& c) { return c->gone; });
        recompute(*it);
    }
}

class ScanRun {
public:
    ScanRun(const ScanOptions& opts, const std::vector<std::string>& name_patterns,
            const std::vector<std::string>& path_patterns, DirNode* root, const std::vector<DirKey>& ancestors,
            const DirNode* reuse, const std::string& reuse_name)
        : opts_(opts), name_patterns_(name_patterns), path_patterns_(path_patterns), root_(root),
          ancestors_(ancestors), reuse_(reuse), reuse_name_(reuse_name), threads_(thread_count(opts.threads)),
          fd_budget_(fd_budget())
    {
    }

    // Returns false if cancelled.
    bool run(int root_fd, const std::string& path, const ProgressFn& progress)
    {
        stack_.push_back({root_, std::make_shared<DirFd>(root_fd, held_fds_), true, path});

        std::vector<std::thread> threads;
        for (unsigned i = 0; i < threads_; ++i) {
            try {
                threads.emplace_back(&ScanRun::worker, this);
            } catch (const std::system_error&) {
                break;
            }
        }
        if (threads.empty()) {
            worker();
            return !cancel_;
        }

        const size_t n = threads.size();
        std::unique_lock lk(mu_);
        while (!done_cv_.wait_for(lk, std::chrono::milliseconds(100), [&] { return exited_ == n; })) {
            if (!progress || cancel_)
                continue;
            std::string where = current_;
            lk.unlock();
            bool keep = progress({items_.load(std::memory_order_relaxed), bytes_.load(std::memory_order_relaxed),
                                  where});
            lk.lock();
            if (!keep) {
                cancel_ = true;
                work_cv_.notify_all();
            }
        }
        lk.unlock();
        for (auto& t : threads)
            t.join();
        return !cancel_;
    }

private:
    void worker()
    {
        std::vector<char> buf(64 * 1024);
        std::vector<WorkItem> out;
        std::unique_lock lk(mu_);
        for (;;) {
            work_cv_.wait(lk, [&] { return !stack_.empty() || active_ == 0 || cancel_; });
            if (cancel_ || stack_.empty())
                break;
            WorkItem item = std::move(stack_.back());
            stack_.pop_back();
            ++active_;
            current_ = item.path;
            lk.unlock();

            process(item, buf, out);

            lk.lock();
            --active_;
            const size_t pushed = out.size();
            for (auto& o : out)
                stack_.push_back(std::move(o));
            out.clear();
            for (size_t i = 1; i < std::min<size_t>(pushed, threads_); ++i)
                work_cv_.notify_one();
        }
        ++exited_;
        lk.unlock();
        work_cv_.notify_all();
        done_cv_.notify_all();
    }

    int open_item(const WorkItem& item) const
    {
        int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
        if (!item.dir->is_link)
            flags |= O_NOFOLLOW;
        if (item.fd)
            return openat(item.fd->fd, item.dir->name(), flags);
        return open_dir(item.path, flags);
    }

    bool excluded(const char* name, const std::string& dir_path) const
    {
        for (const auto& pat : name_patterns_)
            if (fnmatch(pat.c_str(), name, 0) == 0)
                return true;
        if (path_patterns_.empty())
            return false;
        const std::string full = join_path(dir_path, name);
        for (const auto& pat : path_patterns_) {
            if (pat[0] == '/') {
                if (fnmatch(pat.c_str(), full.c_str(), FNM_PATHNAME) == 0)
                    return true;
                continue;
            }
            for (const char* s = std::strchr(full.c_str(), '/'); s; s = std::strchr(s + 1, '/'))
                if (fnmatch(pat.c_str(), s + 1, FNM_PATHNAME) == 0)
                    return true;
        }
        return false;
    }

    bool is_loop(const DirNode* parent, const DirNode* d) const
    {
        for (const DirNode* p = parent; p; p = p->parent)
            if (p->dev == d->dev && p->ino == d->ino)
                return true;
        return std::find(ancestors_.begin(), ancestors_.end(), DirKey{d->dev, d->ino}) != ancestors_.end();
    }

    void process(WorkItem& item, std::vector<char>& buf, std::vector<WorkItem>& out)
    {
        DirNode* dir = item.dir;
        std::shared_ptr<DirFd> self;
        if (item.own_fd) {
            self = std::move(item.fd);
        } else {
            int fd = open_item(item);
            int err = errno;
            item.fd.reset();
            if (fd < 0) {
                if (err == ENOENT)
                    dir->gone = true;
                else if (cloud_only_error(err))
                    dir->cloud = true;
                else
                    dir->read_error = true;
                return;
            }
            self = std::make_shared<DirFd>(fd, held_fds_);
        }
        const int fd = self->fd;

        uint64_t items = 0, bytes = 0;
        std::vector<DirNode*> subdirs;
        DirReader reader(fd, buf);
        while (const char* name = reader.next()) {
            if (is_dot_or_dotdot(name))
                continue;
            if (cancel_.load(std::memory_order_relaxed))
                return;
            if (excluded(name, item.path))
                continue;

            struct stat st;
            NodePtr n;
            if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                if (errno == ENOENT)
                    continue;
                n = make_node(name, NodeType::Other);
                n->read_error = true;
            } else {
                const bool link = S_ISLNK(st.st_mode);
                struct stat target;
                if (link && opts_.follow_links && fstatat(fd, name, &target, 0) == 0)
                    st = target;
                n = make_entry(name, st);
                n->is_link = link;
                bytes += n->own_disk;
            }
            n->parent = dir;
            if (n->is_dir())
                subdirs.push_back(n->as_dir());
            dir->children.push_back(std::move(n));
            ++items;
        }
        if (cloud_only_error(reader.error()))
            dir->cloud = true;
        else if (reader.error())
            dir->read_error = true;
        dir->children.shrink_to_fit();
        items_.fetch_add(items, std::memory_order_relaxed);
        bytes_.fetch_add(bytes, std::memory_order_relaxed);

        // Children open relative to this descriptor, which is immune to path
        // length limits and to the directory being renamed or replaced by a
        // symlink. Under descriptor pressure they fall back to their paths.
        const bool keep_fd = held_fds_.load(std::memory_order_relaxed) < fd_budget_ ||
                             item.path.size() + NAME_MAX + 2 > PATH_MAX;
        for (DirNode* c : subdirs) {
            if (opts_.one_fs && c->dev != root_->dev) {
                c->other_fs = true;
                continue;
            }
            if (reuse_ && dir == root_ && reuse_name_ == c->name() && c->dev == reuse_->dev &&
                c->ino == reuse_->ino) {
                c->total_apparent = reuse_->total_apparent;
                c->total_disk = reuse_->total_disk;
                c->total_items = reuse_->total_items;
                c->newest_mtime = reuse_->newest_mtime;
                c->read_error = reuse_->read_error;
                c->sub_error = reuse_->sub_error;
                c->graft_slot = true;
                continue;
            }
            if (is_loop(dir, c)) {
                c->loop = true;
                continue;
            }
            out.push_back({c, keep_fd ? self : std::shared_ptr<DirFd>(), false, join_path(item.path, c->name())});
        }
    }

    const ScanOptions& opts_;
    const std::vector<std::string>& name_patterns_;
    const std::vector<std::string>& path_patterns_;
    DirNode* root_;
    const std::vector<DirKey>& ancestors_;
    const DirNode* reuse_;
    const std::string& reuse_name_;
    const unsigned threads_;
    const int fd_budget_;
    std::atomic<int> held_fds_{0};

    std::mutex mu_;
    std::condition_variable work_cv_;
    std::condition_variable done_cv_;
    std::vector<WorkItem> stack_;
    unsigned active_ = 0;
    size_t exited_ = 0;
    std::string current_;
    std::atomic<bool> cancel_{false};
    std::atomic<uint64_t> items_{0};
    std::atomic<uint64_t> bytes_{0};
};

} // namespace

Scanner::Scanner(ScanOptions opts, ProgressFn progress) : opts_(std::move(opts)), progress_(std::move(progress))
{
    for (std::string p : opts_.excludes) {
        while (p.size() > 1 && p.back() == '/')
            p.pop_back();
        if (p.empty())
            continue;
        (p.find('/') == std::string::npos ? name_patterns_ : path_patterns_).push_back(p);
    }
}

DirPtr Scanner::scan(const std::string& path, const std::vector<DirKey>& ancestors, const DirNode* reuse,
                     const std::string& reuse_name, std::string& err)
{
    cancelled_ = false;
    int fd = open_dir(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0) {
        err = std::strerror(errno);
        if (fd >= 0)
            close(fd);
        return nullptr;
    }
    DirPtr root(make_entry(path, st).release()->as_dir());

    // The reused subtree was scanned without this directory above it; if it
    // reached this directory through a link, a fresh scan would see a loop there.
    if (reuse && contains_dir(reuse, {st.st_dev, st.st_ino}))
        reuse = nullptr;

    ScanRun run(opts_, name_patterns_, path_patterns_, root.get(), ancestors, reuse, reuse_name);
    if (!run.run(fd, path, progress_)) {
        cancelled_ = true;
        return nullptr;
    }
    finalize(root.get());
    return root;
}

namespace {

struct EntryInfo {
    mode_t mode = 0;
    dev_t dev = 0;
    ino_t ino = 0;
    uint64_t mnt_id = 0;
    bool has_mnt_id = false;
};

#ifdef AT_EMPTY_PATH
constexpr int kEmptyPath = AT_EMPTY_PATH;
#else
constexpr int kEmptyPath = 0;
#endif

bool stat_entry(int dfd, const char* name, int flags, EntryInfo& e)
{
#if defined(__linux__) && defined(STATX_MNT_ID)
    struct statx sx;
    if (statx(dfd, name, flags, STATX_TYPE | STATX_INO | STATX_MNT_ID, &sx) == 0) {
        e.mode = sx.stx_mode;
        e.dev = makedev(sx.stx_dev_major, sx.stx_dev_minor);
        e.ino = sx.stx_ino;
        e.has_mnt_id = (sx.stx_mask & STATX_MNT_ID) != 0;
        e.mnt_id = sx.stx_mnt_id;
        return true;
    }
    if (errno != ENOSYS)
        return false;
#endif
    struct stat st;
    if ((*name ? fstatat(dfd, name, &st, flags) : fstat(dfd, &st)) != 0)
        return false;
    e.mode = st.st_mode;
    e.dev = st.st_dev;
    e.ino = st.st_ino;
    e.has_mnt_id = false;
    return true;
}

class Deleter {
public:
    DeleteResult run(const std::string& dir, const std::string& name)
    {
        int pfd = open_dir(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (pfd < 0) {
            fail(dir, std::strerror(errno));
            return result_;
        }
        if (!stat_entry(pfd, "", kEmptyPath, top_))
            fail(dir, std::strerror(errno));
        else
            remove(pfd, name, join_path(dir, name));
        close(pfd);
        return result_;
    }

private:
    void fail(const std::string& path, const std::string& why)
    {
        if (result_.failed++ == 0)
            result_.first_error = path + ": " + why;
    }

    void remove(int dfd, const std::string& name, const std::string& path)
    {
        EntryInfo e;
        if (!stat_entry(dfd, name.c_str(), AT_SYMLINK_NOFOLLOW, e)) {
            fail(path, std::strerror(errno));
            return;
        }
        if (!S_ISDIR(e.mode)) {
            if (unlinkat(dfd, name.c_str(), 0) != 0)
                fail(path, std::strerror(errno));
            else
                ++result_.removed;
            return;
        }

        // Never descend into another mount, including bind mounts on the same
        // device: their contents merely appear inside this tree.
        if (e.dev != top_.dev || (e.has_mnt_id && top_.has_mnt_id && e.mnt_id != top_.mnt_id)) {
            fail(path, "on a different mount; skipped");
            return;
        }
        DirKey key{e.dev, e.ino};
        if (std::find(stack_.begin(), stack_.end(), key) != stack_.end()) {
            fail(path, "directory loop; skipped");
            return;
        }

        int fd = openat(dfd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            fail(path, std::strerror(errno));
            return;
        }
        DIR* d = fdopendir(fd);
        if (!d) {
            fail(path, dir_error_text(errno));
            close(fd);
            return;
        }
        // An unreadable directory looks empty.
        // Removing it would delete contents that were never displayed to the user.
        std::vector<std::string> names;
        int read_err = 0;
        for (;;) {
            errno = 0;
            struct dirent* ent = readdir(d);
            if (!ent) {
                read_err = errno;
                break;
            }
            if (!is_dot_or_dotdot(ent->d_name))
                names.emplace_back(ent->d_name);
        }
        if (read_err) {
            fail(path, dir_error_text(read_err));
            closedir(d);
            return;
        }

        const uint64_t failed_before = result_.failed;
        stack_.push_back(key);
        for (const auto& n : names)
            remove(fd, n, join_path(path, n));
        stack_.pop_back();
        closedir(d);

        if (result_.failed != failed_before)
            return;
        if (unlinkat(dfd, name.c_str(), AT_REMOVEDIR) != 0)
            fail(path, std::strerror(errno));
        else
            ++result_.removed;
    }

    EntryInfo top_;
    std::vector<DirKey> stack_;
    DeleteResult result_;
};

} // namespace

DeleteResult delete_entry(const std::string& dir, const std::string& name)
{
    return Deleter().run(dir, name);
}
