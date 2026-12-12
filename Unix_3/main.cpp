#include <openssl/evp.h>

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

struct File {
    fs::path path;
    struct stat metadata;
};

File inspect(const fs::path& path) {
    struct stat metadata {};
    if (::lstat(path.c_str(), &metadata) != 0) {
        throw std::system_error(errno, std::generic_category(), path.string());
    }
    if (!S_ISREG(metadata.st_mode)) {
        throw std::runtime_error("Not a regular file: " + path.string());
    }
    return {path, metadata};
}

void require_unchanged(const File& file) {
    const auto current = inspect(file.path).metadata;
    const auto& previous = file.metadata;
    if (current.st_dev != previous.st_dev || current.st_ino != previous.st_ino ||
        current.st_size != previous.st_size ||
        current.st_mtim.tv_sec != previous.st_mtim.tv_sec ||
        current.st_mtim.tv_nsec != previous.st_mtim.tv_nsec ||
        current.st_ctim.tv_sec != previous.st_ctim.tv_sec ||
        current.st_ctim.tv_nsec != previous.st_ctim.tv_nsec) {
        throw std::runtime_error("File changed during processing: " + file.path.string());
    }
}

std::string sha256(const File& file) {
    std::ifstream input(file.path, std::ios::binary);
    if (!input) {
        throw std::runtime_error("Cannot read: " + file.path.string());
    }
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(
        EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!context || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1) {
        throw std::runtime_error("Cannot initialize SHA-256");
    }
    std::array<char, 65536> buffer {};
    while (input.read(buffer.data(), buffer.size()) || input.gcount() != 0) {
        if (EVP_DigestUpdate(context.get(), buffer.data(),
                             static_cast<std::size_t>(input.gcount())) != 1) {
            throw std::runtime_error("Cannot update SHA-256");
        }
    }
    if (input.bad() || !input.eof()) {
        throw std::runtime_error("Read failed: " + file.path.string());
    }
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest {};
    unsigned int length = 0;
    if (EVP_DigestFinal_ex(context.get(), digest.data(), &length) != 1) {
        throw std::runtime_error("Cannot finalize SHA-256");
    }
    require_unchanged(file);
    std::ostringstream result;
    for (unsigned int index = 0; index < length; ++index) {
        result << std::hex << std::setfill('0') << std::setw(2)
               << static_cast<unsigned int>(digest[index]);
    }
    return result.str();
}

bool same_contents(const File& first, const File& second) {
    if (first.metadata.st_size != second.metadata.st_size) {
        return false;
    }
    std::ifstream left(first.path, std::ios::binary);
    std::ifstream right(second.path, std::ios::binary);
    if (!left || !right) {
        throw std::runtime_error("Cannot open files for byte comparison");
    }
    std::array<char, 65536> left_buffer {};
    std::array<char, 65536> right_buffer {};
    do {
        left.read(left_buffer.data(), left_buffer.size());
        right.read(right_buffer.data(), right_buffer.size());
        if (left.bad() || right.bad() ||
            (left.fail() && !left.eof()) || (right.fail() && !right.eof())) {
            throw std::runtime_error("Read failed during byte comparison");
        }
        if (left.gcount() != right.gcount() ||
            !std::equal(left_buffer.begin(), left_buffer.begin() + left.gcount(),
                        right_buffer.begin())) {
            return false;
        }
    } while (!left.eof() && !right.eof());
    require_unchanged(first);
    require_unchanged(second);
    return true;
}

struct TemporaryLink {
    fs::path directory;
    fs::path path;

    explicit TemporaryLink(const fs::path& parent) {
        std::string pattern = (parent / ".hardlink-dedup-XXXXXX").string();
        if (::mkdtemp(pattern.data()) == nullptr) {
            throw std::system_error(errno, std::generic_category(), parent.string());
        }
        directory = pattern;
        path = directory / "link";
    }

    ~TemporaryLink() {
        std::error_code ignored;
        fs::remove(path, ignored);
        fs::remove(directory, ignored);
    }
};

void replace_with_link(File& original, const File& duplicate) {
    require_unchanged(original);
    require_unchanged(duplicate);
    {
        TemporaryLink temporary(duplicate.path.parent_path());
        fs::create_hard_link(original.path, temporary.path);
        require_unchanged(duplicate);
        fs::rename(temporary.path, duplicate.path);
    }
    original = inspect(original.path);
}

std::vector<fs::path> collect_files(const fs::path& root, std::size_t& errors) {
    std::vector<fs::path> files;
    std::vector<fs::path> directories {root};
    while (!directories.empty()) {
        const auto directory = directories.back();
        directories.pop_back();
        std::error_code error;
        fs::directory_iterator iterator(directory, error);
        const fs::directory_iterator end;
        while (!error && iterator != end) {
            const auto entry = *iterator;
            std::error_code status_error;
            const auto status = entry.symlink_status(status_error);
            if (status_error) {
                std::cerr << "ERROR " << entry.path() << ": "
                          << status_error.message() << '\n';
                ++errors;
            } else if (fs::is_regular_file(status)) {
                files.push_back(entry.path());
            } else if (fs::is_directory(status)) {
                directories.push_back(entry.path());
            }
            iterator.increment(error);
        }
        if (error) {
            std::cerr << "ERROR " << directory << ": " << error.message() << '\n';
            ++errors;
        }
    }
    std::sort(files.begin(), files.end());
    return files;
}

int main(int argc, char* argv[]) {
    if (argc != 2) {
        std::cerr << "Usage: hardlink-dedup DIRECTORY\n";
        return 2;
    }
    try {
        const auto root = fs::canonical(argv[1]);
        if (!fs::is_directory(root)) {
            throw std::runtime_error("Expected a directory: " + root.string());
        }
        std::size_t errors = 0;
        std::size_t replaced = 0;
        std::size_t already_linked = 0;
        const auto files = collect_files(root, errors);
        std::map<std::pair<dev_t, std::string>, std::vector<File>> groups;
        for (const auto& path : files) {
            try {
                const auto file = inspect(path);
                const auto digest = sha256(file);
                std::cout << digest << "  " << path << '\n';
                auto& originals = groups[{file.metadata.st_dev, digest}];
                bool matched = false;
                for (auto& original : originals) {
                    require_unchanged(original);
                    if (original.metadata.st_ino == file.metadata.st_ino) {
                        ++already_linked;
                        matched = true;
                        break;
                    }
                    if (same_contents(original, file)) {
                        replace_with_link(original, file);
                        std::cout << "LINK " << file.path << " -> " << original.path << '\n';
                        ++replaced;
                        matched = true;
                        break;
                    }
                }
                if (!matched) {
                    originals.push_back(file);
                }
            } catch (const std::exception& error) {
                std::cerr << "ERROR " << path << ": " << error.what() << '\n';
                ++errors;
            }
        }
        std::cout << "Files: " << files.size() << ", replaced: " << replaced
                  << ", already linked: " << already_linked << ", errors: " << errors << '\n';
        return errors == 0 ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << "ERROR: " << error.what() << '\n';
        return 1;
    }
}
