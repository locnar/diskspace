#pragma once

#include <sys/types.h>

#include <cstdint>
#include <ctime>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

enum class NodeType : uint8_t { File, Dir, Other };

struct Node;
struct DirNode;

struct NodeDeleter {
    void operator()(Node* n) const;
};
using NodePtr = std::unique_ptr<Node, NodeDeleter>;
using DirPtr = std::unique_ptr<DirNode, NodeDeleter>;
using DirKey = std::pair<dev_t, ino_t>;

NodePtr make_node(std::string_view name, NodeType type);

// A node's name is stored inline after the object and its layout depends on
// `type`, so nodes are created only by make_node() and destroyed by NodeDeleter.
struct Node {
    DirNode* parent = nullptr;
    uint64_t own_apparent = 0;
    uint64_t own_disk = 0;
    time_t mtime = 0;
    NodeType type = NodeType::File;
    bool is_link : 1 = false;
    bool hardlinked : 1 = false;
    bool read_error : 1 = false;
    bool sub_error : 1 = false;
    bool other_fs : 1 = false;
    bool loop : 1 = false;
    bool graft_slot : 1 = false;
    bool gone : 1 = false;
    bool cloud : 1 = false;

    Node(const Node&) = delete;
    Node& operator=(const Node&) = delete;

    bool is_dir() const { return type == NodeType::Dir; }
    DirNode* as_dir();
    const DirNode* as_dir() const;
    const char* name() const;
    // A tree root is named by its absolute path; this turns that into its last
    // component when the root becomes a child. Names can never grow in place.
    void strip_to_basename();

    uint64_t own_size(bool apparent) const { return apparent ? own_apparent : own_disk; }
    uint64_t size(bool apparent) const;
    uint64_t items() const;
    time_t newest() const;

protected:
    Node() = default;
    ~Node() = default;

private:
    friend NodePtr make_node(std::string_view name, NodeType type);
    friend struct NodeDeleter;
};

struct DirNode : Node {
    std::vector<NodePtr> children;
    uint64_t total_apparent = 0;
    uint64_t total_disk = 0;
    uint64_t total_items = 1;
    time_t newest_mtime = 0;
    dev_t dev = 0;
    ino_t ino = 0;

private:
    DirNode() = default;
    ~DirNode();
    friend NodePtr make_node(std::string_view name, NodeType type);
    friend struct NodeDeleter;
};

inline DirNode* Node::as_dir() { return static_cast<DirNode*>(this); }
inline const DirNode* Node::as_dir() const { return static_cast<const DirNode*>(this); }

inline const char* Node::name() const
{
    return is_dir() ? reinterpret_cast<const char*>(as_dir() + 1) : reinterpret_cast<const char*>(this + 1);
}

inline uint64_t Node::size(bool apparent) const
{
    if (!is_dir())
        return own_size(apparent);
    return apparent ? as_dir()->total_apparent : as_dir()->total_disk;
}

inline uint64_t Node::items() const { return is_dir() ? as_dir()->total_items : 1; }
inline time_t Node::newest() const { return is_dir() ? as_dir()->newest_mtime : mtime; }

std::string join_path(const std::string& dir, std::string_view name);
std::string node_path(const Node* n);
void recompute(DirNode* d);
void update_ancestors(DirNode* d);
void remove_child(DirNode* parent, const Node* child);

struct ScanOptions {
    bool follow_links = false;
    bool one_fs = false;
    std::vector<std::string> excludes;
    unsigned threads = 0;
};

struct ScanProgress {
    uint64_t items;
    uint64_t bytes;
    const std::string& path;
};

// Called about every 100 ms on the thread that called Scanner::scan(), never
// on a worker thread. Returning false cancels the scan.
using ProgressFn = std::function<bool(const ScanProgress&)>;

class Scanner {
public:
    Scanner(ScanOptions opts, ProgressFn progress);

    // Scans `path` recursively. `ancestors` are the directories above `path`,
    // so that loops back into them are detected as in a scan from higher up.
    // If `reuse` is given and a direct child named `reuse_name` is the same
    // directory, that child is left as a graft_slot placeholder carrying
    // reuse's totals; hand the subtree over with splice_reuse(). Returns
    // nullptr when cancelled or when `path` cannot be opened (err is set).
    DirPtr scan(const std::string& path, const std::vector<DirKey>& ancestors, const DirNode* reuse,
                const std::string& reuse_name, std::string& err);
    bool cancelled() const { return cancelled_; }

private:
    ScanOptions opts_;
    std::vector<std::string> name_patterns_;
    std::vector<std::string> path_patterns_;
    ProgressFn progress_;
    bool cancelled_ = false;
};

DirNode* splice_reuse(DirNode* root, DirPtr& reuse);

struct DeleteResult {
    uint64_t removed = 0;
    uint64_t failed = 0;
    std::string first_error;
};

DeleteResult delete_entry(const std::string& dir, const std::string& name);
