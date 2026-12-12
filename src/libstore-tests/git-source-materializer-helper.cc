// Native fixture: no shell startup files, default PATH, or subprocess tools.
#include <cstdlib>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#ifndef _WIN32
#  include <sys/stat.h>
extern char ** environ;
#endif

int main(int argc, char ** argv)
{
#ifdef _WIN32
    return 77;
#else
    auto mode = std::filesystem::path(argv[0]).filename().string();
    if (mode.starts_with("cleanup")) {
        if (argc != 2 || std::filesystem::current_path() != "/" || std::cin.get() != std::char_traits<char>::eof()
            || (mode == "cleanup-count" && !std::getenv("GIT_DIR")))
            return 86;
        unsigned int variables = 0;
        for (auto entry = environ; *entry; entry++)
            variables++;
        // The environment is empty except for the optional daemon GIT_DIR.
        if (variables != (std::getenv("GIT_DIR") ? 1u : 0u)) {
            // Name what is there (names only), for the caller's diagnostics.
            for (auto entry = environ; *entry; entry++)
                std::cerr << "unexpected environment variable: "
                          << std::string(*entry).substr(0, std::string(*entry).find('=')) << "\n";
            return 87;
        }
        if (mode == "cleanup-fail") {
            std::cerr << "cleanup-failed";
            return 44;
        }
        if (mode == "cleanup-noop")
            return 0;
        if (mode == "cleanup-count")
            std::ofstream(std::filesystem::path(std::getenv("GIT_DIR")) / "cleanups", std::ios::app) << "cleanup\n";
        // Traversal here belongs to the *trusted external helper*, not Nix.
        // A real helper must unmount before deleting and handle its resources.
        std::filesystem::remove_all(argv[1]);
        return 0;
    }
    if (argc != 3)
        return 80;
    auto destination = std::filesystem::path(argv[2]);
    if (mode == "no-output")
        return 0;
    if (mode == "symlink") {
        std::filesystem::create_symlink("missing-target", destination);
        return 0;
    }
    if (mode == "directory") {
        std::filesystem::create_directory(destination);
        // Deliberately not a valid Git tree: trusting the helper means Nix
        // must not traverse this and discover/hash/copy the special file.
        return mkfifo((destination / "must-not-traverse").c_str(), 0600) == 0 ? 0 : 81;
    }
    if (mode == "signal") {
        // Test harnesses can inherit a blocked or ignored SIGTERM. Make this
        // fixture terminate by signal regardless of the parent signal state.
        sigset_t signals;
        sigemptyset(&signals);
        sigaddset(&signals, SIGTERM);
        if (std::signal(SIGTERM, SIG_DFL) == SIG_ERR || sigprocmask(SIG_UNBLOCK, &signals, nullptr) != 0)
            return 88;
        std::cerr << "helper-terminated\n" << std::flush;
        std::raise(SIGTERM);
        return 85;
    }
    if (mode == "verbose-fail") {
        std::cout << "beginning-that-should-be-truncated" << std::string(200000, 'x') << std::flush;
        std::cerr << "last-error-from-helper";
        return 43;
    }

    auto gitDir = std::getenv("GIT_DIR");
    if (!gitDir && mode == "record-count")
        return 82;
    if (mode == "record-count")
        std::ofstream(std::filesystem::path(gitDir) / "calls", std::ios::app) << "call\n";
    unsigned int variables = 0;
    for (auto entry = environ; *entry; entry++)
        variables++;
    if (std::cin.get() != std::char_traits<char>::eof())
        return 83;
    {
        std::ofstream out(destination);
        out << argv[1] << '\n'
            << (gitDir ? gitDir : "") << '\n'
            << std::filesystem::current_path().string() << '\n'
            << variables << '\n';
        if (!out)
            return 84;
    }
    if (mode == "fail") {
        std::cout << "helper-stdout\n";
        std::cerr << "helper-stderr\n";
        return 42;
    }
    return 0;
#endif
}
