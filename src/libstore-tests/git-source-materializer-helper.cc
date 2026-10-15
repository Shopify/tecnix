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
    if (argc != 3)
        return 80;
    auto mode = std::filesystem::path(argv[0]).filename().string();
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
    if (!gitDir)
        return 82;
    unsigned int variables = 0;
    for (auto entry = environ; *entry; entry++)
        variables++;
    if (std::cin.get() != std::char_traits<char>::eof())
        return 83;
    {
        std::ofstream out(destination);
        out << argv[1] << '\n'
            << gitDir << '\n'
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
