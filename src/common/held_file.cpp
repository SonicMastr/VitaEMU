#include "common/held_file.h"

#include <optional>
#include <stdexcept>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace vitaemu {
namespace {

// Nothing if another program holds it.
std::optional<std::intptr_t> hold(const std::filesystem::path& path) {
#ifdef _WIN32
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE)
        return reinterpret_cast<std::intptr_t>(h);
    if (GetLastError() == ERROR_SHARING_VIOLATION)
        return std::nullopt;
#else
    const int file = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (file >= 0 && flock(file, LOCK_EX | LOCK_NB) == 0)
        return file;
    const bool held = file >= 0 && errno == EWOULDBLOCK;
    if (file >= 0)
        close(file);
    if (held)
        return std::nullopt;
#endif
    throw std::runtime_error("cannot open " + path.string() + " to write");
}

}  // namespace

HeldFile::HeldFile(const std::filesystem::path& path, std::chrono::milliseconds patience, const std::function<void()>& waiting) {
    const auto until = std::chrono::steady_clock::now() + patience;
    std::optional<std::intptr_t> handle = hold(path);
    if (!handle && waiting)
        waiting();
    while (!handle) {
        if (std::chrono::steady_clock::now() >= until)
            throw std::runtime_error("another program holds " + path.string());
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        handle = hold(path);
    }
    handle_ = *handle;
}

HeldFile::~HeldFile() {
#ifdef _WIN32
    CloseHandle(reinterpret_cast<HANDLE>(handle_));
#else
    close(static_cast<int>(handle_));
#endif
}

}  // namespace vitaemu
