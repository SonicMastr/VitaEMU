// A file that only one program holds at a time, as a sign that what it belongs to is its alone.
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>

namespace vitaemu {

class HeldFile {
public:
    // Others can still read the file. If another program holds it, `waiting` is
    // called once, and then it waits for `patience`. std::runtime_error if there is no such file,
    // or if it is still held then.
    explicit HeldFile(const std::filesystem::path& path, std::chrono::milliseconds patience = {}, const std::function<void()>& waiting = {});
    ~HeldFile();
    HeldFile(const HeldFile&) = delete;
    HeldFile& operator=(const HeldFile&) = delete;

private:
    std::intptr_t handle_;
};

}  // namespace vitaemu
