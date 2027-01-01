#include "common/io.h"

#include <fstream>

namespace vitaemu {

Bytes read_file(const std::filesystem::path& path) {
    if (std::filesystem::is_directory(path))  // Linux opens one and gives it a size
        throw std::runtime_error("cannot read " + path.string());
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in)
        throw std::runtime_error("cannot open " + path.string());
    const std::streamoff size = in.tellg();
    if (size < 0)  // a stream that cannot seek
        throw std::runtime_error("cannot read " + path.string());
    in.seekg(0);
    Bytes data(static_cast<std::size_t>(size));
    if (size > 0 && !in.read(reinterpret_cast<char*>(data.data()), size))
        throw std::runtime_error("cannot read " + path.string());
    return data;
}

void write_file(const std::filesystem::path& path, ByteSpan data) {
    if (path.has_parent_path())
        std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        throw std::runtime_error("cannot create " + path.string());
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    if (!out)
        throw std::runtime_error("cannot write " + path.string());
}

void write_file_atomic(const std::filesystem::path& path, ByteSpan data) {
    std::filesystem::path temporary = path;
    temporary += ".tmp";
    std::error_code ec;
    try {
        write_file(temporary, data);
    } catch (...) {
        std::filesystem::remove(temporary, ec);
        throw;
    }
    std::filesystem::rename(temporary, path, ec);
    if (ec) {
        std::filesystem::remove(temporary, ec);
        throw std::runtime_error("cannot replace " + path.string());
    }
}

}  // namespace vitaemu
