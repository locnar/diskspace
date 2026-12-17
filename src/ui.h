#pragma once

#include "options.h"
#include "tree.h"

#include <ncurses.h>

#include <memory>
#include <string>
#include <vector>

class App {
public:
    App(Options opt, std::string path);
    ~App();
    App(const App&) = delete;
    App& operator=(const App&) = delete;

    int run();
    const std::string& error() const { return error_; }

private:
    struct Row {
        enum Kind { Parent, Self, Entry } kind;
        Node* node;
        uint64_t size;
        time_t time;
        uint64_t files;
    };

    struct Layout {
        int width;
        bool bar;
        bool time;
    };

    void init_screen();
    void end_screen();

    DirPtr scan(const std::string& path, const std::vector<DirKey>& ancestors, const DirNode* reuse,
                const std::string& reuse_name, bool& cancelled);
    bool on_progress(const ScanProgress& p);

    void handle_key(int ch);
    void move_selection(int delta);
    int list_height() const;
    void enter_selected();
    void go_parent();
    void rescan_current();
    bool rescan_all(const Options& previous);
    void toggle_scan_option(bool Options::*field, const char* label);
    void change_excludes();
    void delete_selected();
    void set_sort(SortKey key);
    void toggle_format(SizeFormat f);

    void rebuild_rows(const std::string& key = {}, int fallback = -1);
    std::string row_key(const Row& r) const;
    std::string selected_key() const;
    bool within_threshold(uint64_t size) const;
    char flag_for(const Row& r) const;
    std::string state_text() const;

    void draw();
    void draw_row(int y, const Row& r, bool selected, const Layout& lay);
    Layout layout() const;

    WINDOW* open_box(int h, int w, const std::string& title);
    void close_box(WINDOW* win);
    void show_help();
    void options_dialog();
    bool edit_excludes(std::vector<std::string>& patterns);
    bool confirm(const std::string& title, const std::vector<std::string>& lines);
    bool input(const std::string& title, const std::string& prompt, std::string& value);

    Options opt_;
    std::string start_;
    DirPtr root_;
    DirNode* cur_ = nullptr;
    std::vector<Row> rows_;
    int sel_ = 0;
    int top_ = 0;
    int size_w_ = 4;
    std::string msg_;
    std::string error_;
    bool quit_ = false;
    bool screen_ = false;
    WINDOW* scan_win_ = nullptr;
};
