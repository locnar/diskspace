#include "ui.h"

#include "util.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace {

enum ColorPair : short { C_HEADER = 1, C_BAR, C_DIR, C_ERR, C_DIALOG, C_DIM, C_SELECT };

constexpr int K_ESC = 27;
constexpr int K_CTRL_B = 2;
constexpr int K_CTRL_F = 6;
constexpr int K_CTRL_U = 21;
constexpr int BAR_W = 10;

bool is_enter(int ch) { return ch == '\n' || ch == '\r' || ch == KEY_ENTER; }
bool is_backspace(int ch) { return ch == KEY_BACKSPACE || ch == 127 || ch == 8; }

attr_t color(short pair) { return has_colors() ? COLOR_PAIR(pair) : A_NORMAL; }

void put(WINDOW* w, int y, int x, const std::string& s, int maxw, attr_t attr = A_NORMAL)
{
    if (maxw <= 0)
        return;
    wattron(w, attr);
    mvwaddstr(w, y, x, fit(s, maxw).c_str());
    wattroff(w, attr);
}

std::string pad_left(const std::string& s, int width)
{
    int w = display_width(s);
    return w >= width ? s : std::string(width - w, ' ') + s;
}

bool scan_options_differ(const Options& a, const Options& b)
{
    return a.follow_links != b.follow_links || a.one_fs != b.one_fs || a.excludes != b.excludes;
}

const char* sort_name(SortKey k)
{
    switch (k) {
    case SortKey::Size: return "size";
    case SortKey::Name: return "name";
    case SortKey::Time: return "time";
    }
    return "";
}

const char* format_name(SizeFormat f)
{
    switch (f) {
    case SizeFormat::Raw: return "bytes";
    case SizeFormat::Human: return "human";
    case SizeFormat::SI: return "si";
    }
    return "";
}

std::string on_off(bool b) { return b ? "on" : "off"; }

void pop_utf8(std::string& s)
{
    while (!s.empty()) {
        unsigned char c = static_cast<unsigned char>(s.back());
        s.pop_back();
        if ((c & 0xC0) != 0x80)
            break;
    }
}

} // namespace

App::App(Options opt, std::string path) : opt_(std::move(opt)), start_(std::move(path)) {}

App::~App() { end_screen(); }

void App::init_screen()
{
    initscr();
    screen_ = true;
    cbreak();
    noecho();
    nonl();
    keypad(stdscr, TRUE);
    set_escdelay(25);
    curs_set(0);
    if (has_colors()) {
        start_color();
        use_default_colors();
        init_pair(C_HEADER, COLOR_BLACK, COLOR_CYAN);
        init_pair(C_BAR, COLOR_GREEN, -1);
        init_pair(C_DIR, COLOR_BLUE, -1);
        init_pair(C_ERR, COLOR_RED, -1);
        init_pair(C_DIALOG, COLOR_WHITE, COLOR_BLUE);
        init_pair(C_DIM, COLOR_YELLOW, -1);
        init_pair(C_SELECT, COLOR_BLACK, COLOR_WHITE);
    }
}

void App::end_screen()
{
    if (scan_win_) {
        delwin(scan_win_);
        scan_win_ = nullptr;
    }
    if (screen_) {
        endwin();
        screen_ = false;
    }
}

int App::run()
{
    init_screen();
    bool cancelled = false;
    auto tree = scan(start_, {}, nullptr, {}, cancelled);
    if (!tree) {
        end_screen();
        error_ = cancelled ? std::string() : msg_;
        return cancelled ? 0 : 1;
    }
    root_ = std::move(tree);
    cur_ = root_.get();
    rebuild_rows();

    while (!quit_) {
        draw();
        doupdate();
        handle_key(getch());
    }
    end_screen();
    return 0;
}

DirPtr App::scan(const std::string& path, const std::vector<DirKey>& ancestors, const DirNode* reuse,
                 const std::string& reuse_name, bool& cancelled)
{
    Scanner scanner({opt_.follow_links, opt_.one_fs, opt_.excludes},
                    [this](const ScanProgress& p) { return on_progress(p); });
    std::string err;
    auto result = scanner.scan(path, ancestors, reuse, reuse_name, err);
    if (scan_win_) {
        delwin(scan_win_);
        scan_win_ = nullptr;
        touchwin(stdscr);
    }
    cancelled = scanner.cancelled();
    if (!err.empty())
        msg_ = path + ": " + err;
    return result;
}

bool App::on_progress(const ScanProgress& p)
{
    if (!scan_win_) {
        draw();
        int sh, sw;
        getmaxyx(stdscr, sh, sw);
        int h = std::min(sh, 8), w = std::min(sw, 72);
        scan_win_ = newwin(h, w, (sh - h) / 2, (sw - w) / 2);
        if (!scan_win_)
            return true;
        keypad(scan_win_, TRUE);
        nodelay(scan_win_, TRUE);
        wbkgd(scan_win_, color(C_DIALOG));
    }

    int w = getmaxx(scan_win_);
    werase(scan_win_);
    box(scan_win_, 0, 0);
    put(scan_win_, 0, 2, " Scanning ", w - 4, A_BOLD);
    put(scan_win_, 2, 2, fit(p.path, w - 4, true), w - 4);
    Options shown = opt_;
    if (shown.format == SizeFormat::Raw)
        shown.format = SizeFormat::Human;
    put(scan_win_, 3, 2, "Items: " + format_count(p.items) + "   Size: " + format_size(p.bytes, shown),
        w - 4);
    put(scan_win_, 5, 2, "Press Esc to cancel", w - 4, A_DIM);
    wnoutrefresh(stdscr);
    wnoutrefresh(scan_win_);
    doupdate();

    int ch;
    while ((ch = wgetch(scan_win_)) != ERR) {
        if (ch == K_ESC || ch == 'q')
            return false;
        if (ch == KEY_RESIZE) {
            delwin(scan_win_);
            scan_win_ = nullptr;
            break;
        }
    }
    return true;
}

int App::list_height() const { return std::max(1, getmaxy(stdscr) - 3); }

void App::move_selection(int delta)
{
    if (rows_.empty())
        return;
    sel_ = std::clamp(sel_ + delta, 0, static_cast<int>(rows_.size()) - 1);
}

void App::handle_key(int ch)
{
    if (ch != KEY_RESIZE && ch != ERR)
        msg_.clear();

    switch (ch) {
    case KEY_UP:
    case 'k': move_selection(-1); break;
    case KEY_DOWN:
    case 'j': move_selection(1); break;
    case KEY_PPAGE:
    case K_CTRL_B: move_selection(-list_height()); break;
    case KEY_NPAGE:
    case K_CTRL_F: move_selection(list_height()); break;
    case KEY_HOME:
    case 'g': sel_ = 0; break;
    case KEY_END:
    case 'G': sel_ = std::max(0, static_cast<int>(rows_.size()) - 1); break;
    case KEY_ENTER:
    case '\n':
    case '\r':
    case KEY_RIGHT: enter_selected(); break;
    case KEY_LEFT:
    case KEY_BACKSPACE:
    case 127:
    case 8: go_parent(); break;
    case 's': set_sort(SortKey::Size); break;
    case 't': set_sort(SortKey::Time); break;
    case 'n': set_sort(SortKey::Name); break;
    case 'a':
        opt_.show_files = !opt_.show_files;
        rebuild_rows(selected_key(), sel_);
        break;
    case 'h': toggle_format(SizeFormat::Human); break;
    case 'H': toggle_format(SizeFormat::SI); break;
    case 'L': toggle_scan_option(&Options::follow_links, "Follow symlinks"); break;
    case 'x': toggle_scan_option(&Options::one_fs, "Stay on one filesystem"); break;
    case 'e': change_excludes(); break;
    case 'r':
    case KEY_F(5): rescan_current(); break;
    case 'd':
    case KEY_DC: delete_selected(); break;
    case 'o':
    case KEY_F(2): options_dialog(); break;
    case '?':
    case KEY_F(1): show_help(); break;
    case 'q':
    case K_ESC: quit_ = true; break;
    default: break;
    }
}

void App::enter_selected()
{
    if (rows_.empty())
        return;
    const Row& r = rows_[sel_];
    if (r.kind == Row::Parent) {
        go_parent();
        return;
    }
    if (r.kind != Row::Entry || !r.node->is_dir())
        return;
    if (r.node->other_fs) {
        msg_ = "Not scanned: on a different filesystem (toggle with x)";
        return;
    }
    if (r.node->loop) {
        msg_ = "Not scanned: directory loop";
        return;
    }
    if (r.node->cloud) {
        msg_ = "Not scanned: cloud-only folder, nothing stored locally (--fetch-cloud lists it)";
        return;
    }
    cur_ = r.node->as_dir();
    top_ = 0;
    rebuild_rows();
}

void App::go_parent()
{
    if (cur_->parent) {
        std::string key = cur_->name();
        cur_ = cur_->parent;
        top_ = 0;
        rebuild_rows(key);
        return;
    }

    const std::string path = root_->name();
    if (path == "/")
        return;
    auto slash = path.rfind('/');
    std::string parent = slash == 0 ? "/" : path.substr(0, slash);
    std::string base = path.substr(slash + 1);

    bool cancelled = false;
    auto tree = scan(parent, {}, root_.get(), base, cancelled);
    if (!tree) {
        if (cancelled)
            msg_ = "Scan cancelled";
        return;
    }
    splice_reuse(tree.get(), root_);
    root_ = std::move(tree);
    cur_ = root_.get();
    top_ = 0;
    rebuild_rows(base);
}

void App::rescan_current()
{
    std::string key = selected_key();
    std::string path = node_path(cur_);
    std::vector<DirKey> ancestors;
    for (const DirNode* p = cur_->parent; p; p = p->parent)
        ancestors.emplace_back(p->dev, p->ino);
    bool cancelled = false;
    auto tree = scan(path, ancestors, nullptr, {}, cancelled);
    if (!tree) {
        if (cancelled)
            msg_ = "Rescan cancelled";
        return;
    }
    if (!cur_->parent) {
        root_ = std::move(tree);
        cur_ = root_.get();
    } else {
        DirNode* parent = cur_->parent;
        tree->strip_to_basename();
        tree->parent = parent;
        tree->is_link = cur_->is_link;
        for (auto& c : parent->children) {
            if (c.get() == cur_) {
                c = std::move(tree);
                cur_ = c->as_dir();
                break;
            }
        }
        update_ancestors(parent);
    }
    rebuild_rows(key, sel_);
}

bool App::rescan_all(const Options& previous)
{
    std::string key = selected_key();
    std::string path = node_path(cur_);
    bool cancelled = false;
    auto tree = scan(path, {}, nullptr, {}, cancelled);
    if (!tree) {
        opt_.follow_links = previous.follow_links;
        opt_.one_fs = previous.one_fs;
        opt_.excludes = previous.excludes;
        if (cancelled)
            msg_ = "Rescan cancelled; scan options left unchanged";
        return false;
    }
    root_ = std::move(tree);
    cur_ = root_.get();
    rebuild_rows(key, sel_);
    return true;
}

void App::toggle_scan_option(bool Options::*field, const char* label)
{
    Options previous = opt_;
    opt_.*field = !(opt_.*field);
    if (rescan_all(previous))
        msg_ = std::string(label) + ": " + on_off(opt_.*field);
}

void App::change_excludes()
{
    auto patterns = opt_.excludes;
    if (!edit_excludes(patterns))
        return;
    Options previous = opt_;
    opt_.excludes = patterns;
    if (rescan_all(previous))
        msg_ = "Exclude patterns: " + std::to_string(opt_.excludes.size());
}

void App::set_sort(SortKey key)
{
    if (opt_.sort == key) {
        opt_.reverse = !opt_.reverse;
    } else {
        opt_.sort = key;
        opt_.reverse = false;
    }
    rebuild_rows(selected_key(), sel_);
}

void App::toggle_format(SizeFormat f)
{
    opt_.format = opt_.format == f ? SizeFormat::Raw : f;
    rebuild_rows(selected_key(), sel_);
}

void App::delete_selected()
{
    if (rows_.empty())
        return;
    const Row& r = rows_[sel_];
    if (r.kind != Row::Entry) {
        msg_ = "The current and parent directory entries cannot be deleted";
        return;
    }
    Node* n = r.node;
    const std::string path = node_path(n);
    Options human = opt_;
    if (human.format == SizeFormat::Raw)
        human.format = SizeFormat::Human;
    const std::string size = format_size(n->size(opt_.apparent), human);

    std::string title;
    std::vector<std::string> lines;
    if (n->is_link) {
        title = "Delete symbolic link";
        lines = {"Delete the symbolic link", path, "", "The link target is not affected."};
    } else if (n->is_dir()) {
        if (n->other_fs || n->loop || n->cloud) {
            msg_ = "Refusing to delete a directory that was not scanned";
            return;
        }
        title = "Delete directory";
        lines = {"Recursively delete the directory", path, "",
                 "This removes " + format_count(n->items()) + " item(s), " + size + "."};
    } else {
        title = "Delete file";
        lines = {"Delete the file", path, "", "Size: " + size};
    }
    lines.push_back("");
    lines.push_back("This cannot be undone.");
    if (!confirm(title, lines)) {
        msg_ = "Delete cancelled";
        return;
    }

    draw();
    WINDOW* win = open_box(5, 72, "Deleting");
    if (win) {
        put(win, 2, 2, fit(path, getmaxx(win) - 4, true), getmaxx(win) - 4);
        wnoutrefresh(win);
        doupdate();
    }

    const int index = sel_;
    const std::string name = n->name();
    DeleteResult res = delete_entry(node_path(cur_), name);
    if (win)
        close_box(win);

    if (res.failed == 0) {
        remove_child(cur_, n);
        update_ancestors(cur_);
        rebuild_rows({}, index);
        msg_ = "Deleted " + name;
        return;
    }
    std::string err = "Delete failed for " + format_count(res.failed) + " item(s): " + res.first_error;
    rescan_current();
    msg_ = err;
}

bool App::within_threshold(uint64_t size) const
{
    if (opt_.threshold > 0)
        return size >= static_cast<uint64_t>(opt_.threshold);
    if (opt_.threshold < 0)
        return size <= static_cast<uint64_t>(-opt_.threshold);
    return true;
}

std::string App::row_key(const Row& r) const
{
    switch (r.kind) {
    case Row::Parent: return "..";
    case Row::Self: return ".";
    case Row::Entry: return r.node->name();
    }
    return {};
}

std::string App::selected_key() const
{
    if (rows_.empty() || sel_ < 0 || sel_ >= static_cast<int>(rows_.size()))
        return {};
    return row_key(rows_[sel_]);
}

void App::rebuild_rows(const std::string& key, int fallback)
{
    rows_.clear();
    if (!cur_)
        return;
    const bool app = opt_.apparent;

    if (cur_->parent || std::strcmp(cur_->name(), "/") != 0)
        rows_.push_back({Row::Parent, cur_->parent, 0, 0, 0});

    Row self{Row::Self, cur_, cur_->own_size(app), cur_->mtime, 0};
    std::vector<Row> entries;
    for (const auto& c : cur_->children) {
        uint64_t s = c->size(app);
        if (!c->is_dir() && !opt_.show_files) {
            self.size += s;
            ++self.files;
            continue;
        }
        if (within_threshold(s))
            entries.push_back({Row::Entry, c.get(), s, c->newest(), 0});
    }

    auto by_name = [](const Row& a, const Row& b) {
        int c = std::strcoll(a.node->name(), b.node->name());
        return c ? c : std::strcmp(a.node->name(), b.node->name());
    };
    auto cmp = [&](const Row& a, const Row& b) {
        int c = 0;
        switch (opt_.sort) {
        case SortKey::Size: c = a.size < b.size ? 1 : (a.size > b.size ? -1 : 0); break;
        case SortKey::Time: c = a.time < b.time ? 1 : (a.time > b.time ? -1 : 0); break;
        case SortKey::Name: c = by_name(a, b); break;
        }
        if (c == 0)
            c = by_name(a, b);
        return opt_.reverse ? c > 0 : c < 0;
    };
    std::sort(entries.begin(), entries.end(), cmp);

    rows_.push_back(self);
    rows_.insert(rows_.end(), entries.begin(), entries.end());

    size_w_ = 4;
    for (const auto& r : rows_)
        if (r.kind != Row::Parent)
            size_w_ = std::max(size_w_, display_width(format_size(r.size, opt_)));

    sel_ = -1;
    if (!key.empty()) {
        for (size_t i = 0; i < rows_.size(); ++i) {
            if (row_key(rows_[i]) == key) {
                sel_ = static_cast<int>(i);
                break;
            }
        }
    }
    if (sel_ < 0) {
        if (fallback >= 0) {
            sel_ = std::min(fallback, static_cast<int>(rows_.size()) - 1);
        } else {
            sel_ = 0;
            for (size_t i = 0; i < rows_.size(); ++i) {
                if (rows_[i].kind == Row::Entry) {
                    sel_ = static_cast<int>(i);
                    break;
                }
            }
        }
    }
}

char App::flag_for(const Row& r) const
{
    if (r.kind != Row::Entry) {
        if (r.kind == Row::Self && cur_->read_error)
            return '!';
        if (r.kind == Row::Self && cur_->cloud)
            return 'c';
        return ' ';
    }
    const Node* n = r.node;
    if (n->read_error) return '!';
    if (n->loop) return '~';
    if (n->other_fs) return '>';
    if (n->cloud) return 'c';
    if (n->sub_error) return '.';
    if (n->is_link) return '@';
    if (n->hardlinked) return 'H';
    return ' ';
}

std::string App::state_text() const
{
    bool descending = (opt_.sort != SortKey::Name) != opt_.reverse;
    std::string s = std::string("sort:") + sort_name(opt_.sort) + (descending ? "-desc" : "-asc");
    s += "  fmt:";
    s += format_name(opt_.format);
    if (opt_.format == SizeFormat::Raw && opt_.block_size != 1)
        s += "/" + format_block_size(opt_.block_size);
    s += opt_.apparent ? "  apparent" : "  disk";
    s += "  files:" + on_off(opt_.show_files);
    s += "  L:" + on_off(opt_.follow_links);
    s += "  x:" + on_off(opt_.one_fs);
    if (!opt_.excludes.empty())
        s += "  excl:" + std::to_string(opt_.excludes.size());
    if (opt_.threshold)
        s += "  t:" + std::string(opt_.threshold < 0 ? "-" : "") +
             format_block_size(static_cast<uint64_t>(std::llabs(opt_.threshold)));
    return s + " ";
}

App::Layout App::layout() const
{
    Layout lay{getmaxx(stdscr), true, true};
    const int name_min = 16;
    int fixed = 2 + size_w_ + 1 + (BAR_W + 3) + 7 + 17;
    if (fixed + name_min > lay.width) {
        lay.bar = false;
        fixed -= BAR_W + 3;
    }
    if (fixed + name_min > lay.width)
        lay.time = false;
    return lay;
}

void App::draw_row(int y, const Row& r, bool selected, const Layout& lay)
{
    const int w = lay.width;
    const attr_t base = !selected ? A_NORMAL : has_colors() ? color(C_SELECT) : A_REVERSE;
    auto attr = [&](attr_t extra) { return selected ? base | (extra & A_BOLD) : extra; };

    if (selected) {
        attron(base);
        mvhline(y, 0, ' ', w);
        attroff(base);
    }

    int x = 0;
    char flag = flag_for(r);
    put(stdscr, y, x, std::string(1, flag), w - x,
        attr(std::strchr("!.~>", flag) ? color(C_ERR) | A_BOLD : A_NORMAL));
    x += 2;

    const uint64_t total = cur_->size(opt_.apparent);
    const bool has_size = r.kind != Row::Parent;
    if (has_size)
        put(stdscr, y, x, pad_left(format_size(r.size, opt_), size_w_), w - x, attr(A_NORMAL));
    x += size_w_ + 1;

    double pct = total ? 100.0 * static_cast<double>(r.size) / static_cast<double>(total) : 0.0;
    if (lay.bar) {
        if (has_size) {
            int filled = std::clamp(static_cast<int>(std::lround(pct / 100.0 * BAR_W)), 0, BAR_W);
            put(stdscr, y, x, "[", w - x, attr(A_NORMAL));
            put(stdscr, y, x + 1, std::string(filled, '#'), w - x - 1, attr(color(C_BAR) | A_BOLD));
            put(stdscr, y, x + 1 + filled, std::string(BAR_W - filled, ' ') + "]", w - x - 1 - filled,
                attr(A_NORMAL));
        }
        x += BAR_W + 3;
    }

    if (has_size) {
        char buf[16];
        std::snprintf(buf, sizeof buf, "%5.1f%%", pct);
        put(stdscr, y, x, buf, w - x, attr(A_NORMAL));
    }
    x += 7;

    if (lay.time) {
        if (has_size)
            put(stdscr, y, x, format_time(r.time), w - x, attr(A_NORMAL));
        x += 17;
    }

    switch (r.kind) {
    case Row::Parent:
        put(stdscr, y, x, "..", w - x, attr(color(C_DIR) | A_BOLD));
        break;
    case Row::Self: {
        put(stdscr, y, x, ".", w - x, attr(color(C_DIR) | A_BOLD));
        if (!opt_.show_files)
            put(stdscr, y, x + 2, "(" + format_count(r.files) + " file" + (r.files == 1 ? "" : "s") + ")",
                w - x - 2, attr(color(C_DIM)));
        break;
    }
    case Row::Entry:
        if (r.node->is_dir())
            put(stdscr, y, x, std::string(r.node->name()) + "/", w - x, attr(color(C_DIR) | A_BOLD));
        else
            put(stdscr, y, x, r.node->name(), w - x, attr(A_NORMAL));
        break;
    }
}

void App::draw()
{
    erase();
    int h, w;
    getmaxyx(stdscr, h, w);
    const attr_t bar_attr = has_colors() ? color(C_HEADER) : A_REVERSE;

    attron(bar_attr);
    mvhline(0, 0, ' ', w);
    std::string right;
    if (cur_)
        right = "Total: " + format_size(cur_->size(opt_.apparent), opt_) +
                "  Items: " + format_count(cur_->total_items - 1) + " ";
    int rw = display_width(right);
    const std::string label = " ds  ";
    put(stdscr, 0, 0, label, w, bar_attr | A_BOLD);
    int avail = w - static_cast<int>(label.size()) - rw - 1;
    if (avail > 0)
        put(stdscr, 0, static_cast<int>(label.size()), fit(cur_ ? node_path(cur_) : start_, avail, true),
            avail, bar_attr | A_BOLD);
    if (rw < w)
        put(stdscr, 0, w - rw, right, rw, bar_attr);
    attroff(bar_attr);

    if (cur_) {
        Layout lay = layout();
        std::string hdr = "  " + pad_left("Size", size_w_) + " ";
        if (lay.bar)
            hdr += std::string(BAR_W + 3, ' ');
        hdr += "  Pct  ";
        if (lay.time)
            hdr += "Modified         ";
        hdr += "Name";
        put(stdscr, 1, 0, hdr, w, A_UNDERLINE | A_BOLD);

        const int lh = list_height();
        const int n = static_cast<int>(rows_.size());
        if (sel_ < top_)
            top_ = sel_;
        if (sel_ >= top_ + lh)
            top_ = sel_ - lh + 1;
        top_ = std::clamp(top_, 0, std::max(0, n - lh));
        for (int i = 0; i < lh && top_ + i < n; ++i)
            draw_row(2 + i, rows_[top_ + i], top_ + i == sel_, lay);
    }

    attron(bar_attr);
    mvhline(h - 1, 0, ' ', w);
    if (!msg_.empty()) {
        put(stdscr, h - 1, 1, msg_, w - 2, bar_attr | A_BOLD);
    } else {
        const std::string left = " ?:help  o:options  q:quit";
        const std::string state = state_text();
        int sw = display_width(state);
        put(stdscr, h - 1, 0, left, w, bar_attr);
        if (sw + display_width(left) + 2 <= w)
            put(stdscr, h - 1, w - sw, state, sw, bar_attr);
    }
    attroff(bar_attr);
    wnoutrefresh(stdscr);
}

WINDOW* App::open_box(int h, int w, const std::string& title)
{
    int sh, sw;
    getmaxyx(stdscr, sh, sw);
    h = std::min(h, sh);
    w = std::min(w, sw);
    WINDOW* win = newwin(h, w, (sh - h) / 2, (sw - w) / 2);
    if (!win)
        return nullptr;
    keypad(win, TRUE);
    wbkgd(win, color(C_DIALOG));
    werase(win);
    box(win, 0, 0);
    if (!title.empty())
        put(win, 0, 2, " " + title + " ", w - 4, A_BOLD);
    return win;
}

void App::close_box(WINDOW* win)
{
    delwin(win);
    touchwin(stdscr);
}

void App::show_help()
{
    static const std::vector<std::string> text = {
        "Navigation",
        "  Up/Down, k/j          Move the selection",
        "  PgUp/PgDn, ^B/^F      Page up/down",
        "  Home/End, g/G         Go to top/bottom",
        "  Enter, Right          Open the selected directory",
        "  Left, Backspace       Go to the parent directory",
        "",
        "Sorting (press again to reverse)",
        "  s                     Sort by size",
        "  t                     Sort by modification time",
        "  n                     Sort by name",
        "",
        "Display",
        "  a                     Toggle individual files / single '.' entry",
        "  h                     Toggle human-readable sizes (powers of 1024)",
        "  H                     Toggle SI sizes (powers of 1000)",
        "",
        "Scanning",
        "  L                     Toggle following symbolic links",
        "  x                     Toggle staying on one filesystem",
        "  e                     Edit exclude patterns",
        "  r, F5                 Rescan the current directory",
        "",
        "Other",
        "  d, Del                Delete the selected entry",
        "  o, F2                 Options",
        "  ?, F1                 This help",
        "  q, Esc                Quit",
        "",
        "Flags",
        "  !  could not be read          .  error below this directory",
        "  >  other filesystem           ~  directory loop (not scanned)",
        "  @  symbolic link              H  file with multiple hard links",
        "  c  cloud-only folder",
        "",
        "Directory times are the newest modification time in the subtree.",
    };

    int scroll = 0;
    for (;;) {
        draw();
        int sh = getmaxy(stdscr);
        int h = std::min(sh, static_cast<int>(text.size()) + 4);
        WINDOW* win = open_box(h, 72, "Help");
        if (!win)
            return;
        int bw = getmaxx(win), visible = getmaxy(win) - 4;
        int max_scroll = std::max(0, static_cast<int>(text.size()) - visible);
        scroll = std::clamp(scroll, 0, max_scroll);
        for (int i = 0; i < visible && scroll + i < static_cast<int>(text.size()); ++i) {
            const auto& line = text[scroll + i];
            put(win, 1 + i, 2, line, bw - 4, (!line.empty() && line[0] != ' ') ? A_BOLD : A_NORMAL);
        }
        put(win, getmaxy(win) - 2, 2,
            max_scroll ? "Up/Down to scroll, any other key to close" : "Press any key to close", bw - 4,
            A_DIM);
        wnoutrefresh(win);
        doupdate();
        int ch = wgetch(win);
        close_box(win);
        if (ch == KEY_RESIZE)
            continue;
        if (ch == KEY_UP || ch == 'k')
            --scroll;
        else if (ch == KEY_DOWN || ch == 'j')
            ++scroll;
        else if (ch == KEY_PPAGE)
            scroll -= visible;
        else if (ch == KEY_NPAGE)
            scroll += visible;
        else
            return;
    }
}

bool App::confirm(const std::string& title, const std::vector<std::string>& lines)
{
    for (;;) {
        draw();
        int width = 40;
        for (const auto& l : lines)
            width = std::max(width, display_width(l) + 6);
        WINDOW* win = open_box(static_cast<int>(lines.size()) + 5, width, title);
        if (!win)
            return false;
        int bw = getmaxx(win);
        for (size_t i = 0; i < lines.size(); ++i)
            put(win, 1 + static_cast<int>(i), 3, fit(lines[i], bw - 6, true), bw - 6, i == 0 ? A_BOLD : 0);
        put(win, getmaxy(win) - 2, 3, "Press y to confirm, any other key to cancel", bw - 6, A_BOLD);
        wnoutrefresh(win);
        doupdate();
        int ch = wgetch(win);
        close_box(win);
        if (ch == KEY_RESIZE)
            continue;
        return ch == 'y' || ch == 'Y';
    }
}

bool App::input(const std::string& title, const std::string& prompt, std::string& value)
{
    std::string buf = value;
    curs_set(1);
    for (;;) {
        draw();
        WINDOW* win = open_box(7, 64, title);
        if (!win) {
            curs_set(0);
            return false;
        }
        int bw = getmaxx(win);
        put(win, 1, 2, prompt, bw - 4);
        std::string shown = fit(buf, bw - 5, true);
        put(win, 3, 2, shown, bw - 4, A_BOLD);
        put(win, 5, 2, "Enter: accept   Esc: cancel   ^U: clear", bw - 4, A_DIM);
        wmove(win, 3, 2 + display_width(shown));
        wnoutrefresh(win);
        doupdate();
        int ch = wgetch(win);
        close_box(win);
        if (is_enter(ch)) {
            value = buf;
            curs_set(0);
            return true;
        }
        if (ch == K_ESC) {
            curs_set(0);
            return false;
        }
        if (is_backspace(ch))
            pop_utf8(buf);
        else if (ch == K_CTRL_U)
            buf.clear();
        else if (ch >= 32 && ch < 256 && ch != 127)
            buf += static_cast<char>(ch);
    }
}

bool App::edit_excludes(std::vector<std::string>& patterns)
{
    const auto original = patterns;
    int idx = 0;
    for (;;) {
        draw();
        const int n = static_cast<int>(patterns.size());
        int sh = getmaxy(stdscr);
        WINDOW* win = open_box(std::min(sh, std::max(n, 1) + 7), 64, "Exclude patterns");
        if (!win)
            return patterns != original;
        int bw = getmaxx(win), bh = getmaxy(win);
        put(win, 1, 2, "Wildcards match names; with '/' they match trailing paths", bw - 4, A_DIM);
        int visible = bh - 5;
        idx = std::clamp(idx, 0, std::max(0, n - 1));
        int first = std::max(0, idx - visible + 1);
        if (n == 0)
            put(win, 3, 4, "(none)", bw - 6, A_DIM);
        for (int i = 0; i < visible && first + i < n; ++i) {
            bool sel = first + i == idx;
            if (sel) {
                wattron(win, A_REVERSE);
                mvwhline(win, 3 + i, 2, ' ', bw - 4);
                wattroff(win, A_REVERSE);
            }
            put(win, 3 + i, 4, patterns[first + i], bw - 6, sel ? A_REVERSE : A_NORMAL);
        }
        put(win, bh - 2, 2, "a: add   Enter: edit   d: delete   Esc: done", bw - 4, A_BOLD);
        wnoutrefresh(win);
        doupdate();
        int ch = wgetch(win);
        close_box(win);

        if (ch == KEY_UP || ch == 'k') {
            --idx;
        } else if (ch == KEY_DOWN || ch == 'j') {
            ++idx;
        } else if (ch == 'a' || ch == KEY_IC) {
            std::string pat;
            if (input("Add exclude pattern", "Pattern (e.g. *.o or node_modules):", pat) && !pat.empty()) {
                patterns.push_back(pat);
                idx = static_cast<int>(patterns.size()) - 1;
            }
        } else if (is_enter(ch) && n > 0) {
            std::string pat = patterns[idx];
            if (input("Edit exclude pattern", "Pattern (empty to remove):", pat)) {
                if (pat.empty())
                    patterns.erase(patterns.begin() + idx);
                else
                    patterns[idx] = pat;
            }
        } else if ((ch == 'd' || ch == KEY_DC) && n > 0) {
            patterns.erase(patterns.begin() + idx);
        } else if (ch == K_ESC || ch == 'q' || ch == 'e') {
            return patterns != original;
        }
    }
}

void App::options_dialog()
{
    const Options before = opt_;
    const std::string key = selected_key();
    enum Item { Format, Block, Usage, Files, Follow, OneFs, Excludes, Threshold, Sort, Reverse, Count };
    int idx = 0;

    for (;;) {
        auto value = [&](int item) -> std::string {
            switch (item) {
            case Format:
                return opt_.format == SizeFormat::Raw     ? "Full digits"
                       : opt_.format == SizeFormat::Human ? "Human-readable (1024)"
                                                          : "SI (1000)";
            case Block: return format_block_size(opt_.block_size) + (opt_.block_size == 1 ? " (bytes)" : "");
            case Usage: return opt_.apparent ? "Apparent size" : "Disk usage";
            case Files: return opt_.show_files ? "Individually" : "As single '.' entry";
            case Follow: return on_off(opt_.follow_links);
            case OneFs: return on_off(opt_.one_fs);
            case Excludes: return std::to_string(opt_.excludes.size()) + " pattern(s)...";
            case Threshold:
                if (!opt_.threshold)
                    return "none";
                return (opt_.threshold < 0 ? "at most " : "at least ") +
                       format_block_size(static_cast<uint64_t>(std::llabs(opt_.threshold)));
            case Sort: return sort_name(opt_.sort);
            case Reverse: return on_off(opt_.reverse);
            }
            return {};
        };
        static const char* labels[Count] = {
            "Size format", "Block size", "Count", "Show files", "Follow symlinks",
            "One filesystem", "Exclude", "Threshold", "Sort by", "Reverse sort",
        };

        draw();
        WINDOW* win = open_box(Count + 6, 60, "Options");
        if (!win)
            return;
        int bw = getmaxx(win);
        for (int i = 0; i < Count; ++i) {
            attr_t a = i == idx ? A_REVERSE : A_NORMAL;
            if (i == idx) {
                wattron(win, A_REVERSE);
                mvwhline(win, 2 + i, 2, ' ', bw - 4);
                wattroff(win, A_REVERSE);
            }
            put(win, 2 + i, 3, labels[i], 18, a | A_BOLD);
            put(win, 2 + i, 22, value(i), bw - 24, a);
        }
        put(win, getmaxy(win) - 2, 2, "Enter/Space: change   Esc: close", bw - 4, A_DIM);
        wnoutrefresh(win);
        doupdate();
        int ch = wgetch(win);
        close_box(win);

        if (ch == KEY_UP || ch == 'k') {
            idx = (idx + Count - 1) % Count;
        } else if (ch == KEY_DOWN || ch == 'j') {
            idx = (idx + 1) % Count;
        } else if (is_enter(ch) || ch == ' ' || ch == KEY_RIGHT) {
            switch (idx) {
            case Format:
                opt_.format = opt_.format == SizeFormat::Raw     ? SizeFormat::Human
                              : opt_.format == SizeFormat::Human ? SizeFormat::SI
                                                                 : SizeFormat::Raw;
                break;
            case Block: {
                std::string text = format_block_size(opt_.block_size);
                int64_t v;
                if (input("Block size", "Scale for full-digit sizes (e.g. 1, 1K, 1M, 1MB):", text)) {
                    if (parse_size(text, v) && v > 0)
                        opt_.block_size = static_cast<uint64_t>(v);
                    else
                        msg_ = "Invalid block size: " + text;
                }
                break;
            }
            case Usage: opt_.apparent = !opt_.apparent; break;
            case Files: opt_.show_files = !opt_.show_files; break;
            case Follow: opt_.follow_links = !opt_.follow_links; break;
            case OneFs: opt_.one_fs = !opt_.one_fs; break;
            case Excludes: edit_excludes(opt_.excludes); break;
            case Threshold: {
                std::string text = opt_.threshold
                                       ? (opt_.threshold < 0 ? "-" : "") +
                                             format_block_size(static_cast<uint64_t>(std::llabs(opt_.threshold)))
                                       : std::string();
                int64_t v = 0;
                if (input("Threshold", "Hide entries smaller than SIZE (negative: larger than):", text)) {
                    if (text.empty())
                        opt_.threshold = 0;
                    else if (parse_size(text, v))
                        opt_.threshold = v;
                    else
                        msg_ = "Invalid threshold: " + text;
                }
                break;
            }
            case Sort:
                opt_.sort = opt_.sort == SortKey::Size   ? SortKey::Name
                            : opt_.sort == SortKey::Name ? SortKey::Time
                                                         : SortKey::Size;
                break;
            case Reverse: opt_.reverse = !opt_.reverse; break;
            }
        } else if (ch == K_ESC || ch == 'q' || ch == 'o' || ch == KEY_F(2)) {
            break;
        }
    }

    if (scan_options_differ(before, opt_)) {
        std::string err = msg_;
        if (rescan_all(before) && !err.empty())
            msg_ = err;
        return;
    }
    rebuild_rows(key, sel_);
}
