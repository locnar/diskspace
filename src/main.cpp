#include "options.h"
#include "ui.h"
#include "util.h"

#include <getopt.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <clocale>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace {

constexpr const char* VERSION = "1.0.0";

void usage(std::ostream& out)
{
    out << "Usage: ds [OPTION]... [PATH]\n"
           "Interactively browse the disk usage of PATH (default: the current directory).\n"
           "\n"
           "  -a, --all              list files individually instead of a single '.' entry\n"
           "      --apparent-size    use apparent sizes rather than disk usage\n"
           "  -b, --bytes            equivalent to '--apparent-size --block-size=1'\n"
           "  -B, --block-size=SIZE  scale full-digit sizes by SIZE (e.g. 1K, 1M, 1MB)\n"
           "  -k                     like --block-size=1K\n"
           "  -m                     like --block-size=1M\n"
           "  -h, --human-readable   print sizes in powers of 1024 (e.g. 1023M)\n"
           "      --si               print sizes in powers of 1000 (e.g. 1.1G)\n"
           "  -L, --dereference      follow symbolic links\n"
           "  -P, --no-dereference   don't follow symbolic links (default)\n"
           "  -x, --one-file-system  skip directories on different file systems\n"
           "      --fetch-cloud      also list cloud-only folders (macOS); slow, as each\n"
           "                         listing is fetched from the cloud provider\n"
           "      --exclude=PATTERN  exclude entries whose name matches PATTERN; a PATTERN\n"
           "                         containing '/' matches trailing path components\n"
           "  -X, --exclude-from=FILE  exclude files that match any pattern in FILE\n"
           "  -t, --threshold=SIZE   hide entries smaller than SIZE if positive,\n"
           "                         or larger than SIZE if negative\n"
           "      --sort=WORD        sort by WORD: size (default), name, time\n"
           "  -r, --reverse          reverse the sort order\n"
           "      --help             display this help and exit\n"
           "      --version          output version information and exit\n"
           "\n"
           "Hard-linked files are counted in every directory that links to them.\n"
           "Press ? inside the program for key bindings.\n";
}

// Scanning keeps a descriptor open for each directory whose subdirectories are
// still queued, so allow as many as the hard limit permits.
void raise_fd_limit()
{
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < rl.rlim_max) {
        rl.rlim_cur = rl.rlim_max;
        setrlimit(RLIMIT_NOFILE, &rl);
    }
}

// On macOS a cloud drive's folders start out "dataless".
// Listing one makes the system fetch its contents from the provider, which is exceptionally slow in most cases.
// The folder isn't storing anything on this machine, so have the kernel fail those listings with EDEADLK unless
// explictly asked to fetch. The scanner marks the folder cloud-only.
void set_cloud_policy(bool fetch)
{
#ifdef __APPLE__
    setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_PROCESS,
                   fetch ? IOPOL_MATERIALIZE_DATALESS_FILES_ON : IOPOL_MATERIALIZE_DATALESS_FILES_OFF);
#else
    (void)fetch;
#endif
}

[[noreturn]] void die(const std::string& msg)
{
    std::cerr << "ds: " << msg << "\n";
    std::exit(1);
}

[[noreturn]] void bad_usage(const std::string& msg)
{
    std::cerr << "ds: " << msg << "\nTry 'ds --help' for more information.\n";
    std::exit(1);
}

uint64_t block_size_arg(const char* arg)
{
    int64_t v;
    if (!parse_size(arg, v) || v <= 0)
        bad_usage(std::string("invalid block size: '") + arg + "'");
    return static_cast<uint64_t>(v);
}

std::string normalize(const std::string& path)
{
    std::error_code ec;
    auto abs = std::filesystem::absolute(path, ec);
    if (ec)
        die(path + ": " + ec.message());
    std::string s = abs.lexically_normal().string();
    while (s.size() > 1 && s.back() == '/')
        s.pop_back();
    return s;
}

enum LongOnly { OPT_APPARENT = 256, OPT_SI, OPT_EXCLUDE, OPT_FETCH_CLOUD, OPT_SORT, OPT_HELP, OPT_VERSION };

} // namespace

int main(int argc, char** argv)
{
    std::setlocale(LC_ALL, "");

    static const option longopts[] = {
        {"all", no_argument, nullptr, 'a'},
        {"apparent-size", no_argument, nullptr, OPT_APPARENT},
        {"bytes", no_argument, nullptr, 'b'},
        {"block-size", required_argument, nullptr, 'B'},
        {"human-readable", no_argument, nullptr, 'h'},
        {"si", no_argument, nullptr, OPT_SI},
        {"dereference", no_argument, nullptr, 'L'},
        {"no-dereference", no_argument, nullptr, 'P'},
        {"one-file-system", no_argument, nullptr, 'x'},
        {"exclude", required_argument, nullptr, OPT_EXCLUDE},
        {"fetch-cloud", no_argument, nullptr, OPT_FETCH_CLOUD},
        {"exclude-from", required_argument, nullptr, 'X'},
        {"threshold", required_argument, nullptr, 't'},
        {"sort", required_argument, nullptr, OPT_SORT},
        {"reverse", no_argument, nullptr, 'r'},
        {"help", no_argument, nullptr, OPT_HELP},
        {"version", no_argument, nullptr, OPT_VERSION},
        {nullptr, 0, nullptr, 0},
    };

    Options opt;
    int c;
    while ((c = getopt_long(argc, argv, "abB:kmhLPxX:t:r", longopts, nullptr)) != -1) {
        switch (c) {
        case 'a': opt.show_files = true; break;
        case OPT_APPARENT: opt.apparent = true; break;
        case 'b':
            opt.apparent = true;
            opt.block_size = 1;
            opt.format = SizeFormat::Raw;
            break;
        case 'B':
            opt.block_size = block_size_arg(optarg);
            opt.format = SizeFormat::Raw;
            break;
        case 'k':
            opt.block_size = 1024;
            opt.format = SizeFormat::Raw;
            break;
        case 'm':
            opt.block_size = 1024 * 1024;
            opt.format = SizeFormat::Raw;
            break;
        case 'h': opt.format = SizeFormat::Human; break;
        case OPT_SI: opt.format = SizeFormat::SI; break;
        case 'L': opt.follow_links = true; break;
        case 'P': opt.follow_links = false; break;
        case 'x': opt.one_fs = true; break;
        case OPT_EXCLUDE: opt.excludes.emplace_back(optarg); break;
        case OPT_FETCH_CLOUD: opt.fetch_cloud = true; break;
        case 'X': {
            std::ifstream in(optarg);
            if (!in)
                die(std::string(optarg) + ": " + std::strerror(errno));
            std::string line;
            while (std::getline(in, line))
                if (!line.empty())
                    opt.excludes.push_back(line);
            break;
        }
        case 't': {
            int64_t v;
            if (!parse_size(optarg, v))
                bad_usage(std::string("invalid threshold: '") + optarg + "'");
            opt.threshold = v;
            break;
        }
        case OPT_SORT: {
            std::string w = optarg;
            if (w == "size")
                opt.sort = SortKey::Size;
            else if (w == "name")
                opt.sort = SortKey::Name;
            else if (w == "time")
                opt.sort = SortKey::Time;
            else
                bad_usage("invalid sort key: '" + w + "' (use size, name or time)");
            break;
        }
        case 'r': opt.reverse = true; break;
        case OPT_HELP: usage(std::cout); return 0;
        case OPT_VERSION: std::cout << "ds (diskspace) " << VERSION << "\n"; return 0;
        default: bad_usage("invalid option");
        }
    }

    if (argc - optind > 1)
        bad_usage("only one PATH may be given");
    const std::string path = normalize(optind < argc ? argv[optind] : ".");

    struct stat st;
    if (::stat(path.c_str(), &st) != 0)
        die(path + ": " + std::strerror(errno));
    if (!S_ISDIR(st.st_mode))
        die(path + ": Not a directory");
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO))
        die("must be run in a terminal");

    raise_fd_limit();
    set_cloud_policy(opt.fetch_cloud);
    App app(opt, path);
    int rc = app.run();
    if (!app.error().empty())
        std::cerr << "ds: " << app.error() << "\n";
    return rc;
}
