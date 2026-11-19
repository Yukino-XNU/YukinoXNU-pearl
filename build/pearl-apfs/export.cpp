// Read the pinned Apple APFS components directly, without a FUSE mount or uid mapping.
// Host extraction only: this program cannot open a block device or write a source image.
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <vector>
#include "ApfsLib/ApfsContainer.h"
#include "ApfsLib/ApfsDir.h"
#include "ApfsLib/ApfsVolume.h"
#include "ApfsLib/Decmpfs.h"
#include "ApfsLib/Device.h"
#include "ApfsLib/GptPartitionMap.h"

namespace fs = std::filesystem;

static std::string quoted(const std::string &s) {
    static const char hex[] = "0123456789abcdef";
    std::string r = "\"";
    for (unsigned char c : s) {
        if (c == '\\' || c == '"') { r += '\\'; r += c; }
        else if (c < 32) { r += "\\u00"; r += hex[c >> 4]; r += hex[c & 15]; }
        else r += c;
    }
    return r + '"';
}

static void require(bool ok, const std::string &what) {
    if (!ok) throw std::runtime_error(what);
}

class Exporter {
    ApfsDir dir;
    fs::path root, attrs;
    std::ofstream inventory;
    std::set<uint64_t> ancestors;
    uint64_t count = 0, bytes = 0, xindex = 0;

    void write_file(const fs::path &path, const ApfsDir::Inode &ino, uint64_t oid,
                    uint64_t &length) {
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        require(bool(f), "create " + path.string());
        if (ino.bsd_flags & APFS_UF_COMPRESSED) {
            std::vector<uint8_t> header, content;
            require(dir.GetAttribute(header, oid, "com.apple.decmpfs"), "read decmpfs");
            require(DecompressFile(dir, oid, content, header), "decompress " + path.string());
            length = content.size();
            if (length) f.write(reinterpret_cast<const char *>(content.data()), length);
        } else {
            length = ino.ds_size;
            std::vector<uint8_t> buffer(4u << 20);
            for (uint64_t at = 0; at < length;) {
                size_t n = std::min<uint64_t>(buffer.size(), length - at);
                require(dir.ReadFile(buffer.data(), ino.private_id, at, n),
                        "read " + path.string() + " at " + std::to_string(at));
                f.write(reinterpret_cast<const char *>(buffer.data()), n);
                at += n;
            }
        }
        f.close();
        require(bool(f), "write " + path.string());
        bytes += length;
    }

    void visit(uint64_t oid, const std::string &name, unsigned depth) {
        require(depth < 128, "source directory depth exceeds bound");
        ApfsDir::Inode ino;
        require(dir.GetInode(ino, oid), "read inode " + std::to_string(oid));
        fs::path path = root / name;
        uint64_t length = 0;
        std::string link;
        auto kind = ino.mode & S_IFMT;
        if (kind == S_IFDIR) {
            require(ancestors.insert(oid).second, "source directory cycle");
            require(fs::create_directories(path) || fs::is_directory(path), "mkdir " + path.string());
        } else if (kind == S_IFLNK) {
            std::vector<uint8_t> target;
            require(dir.GetAttribute(target, oid, "com.apple.fs.symlink"), "read symlink");
            if (!target.empty() && target.back() == 0) target.pop_back();
            link.assign(target.begin(), target.end());
            require(link.find('\0') == std::string::npos, "embedded NUL in symlink");
            fs::create_symlink(link, path);
            length = target.size();
        } else if (kind == S_IFREG) {
            write_file(path, ino, oid, length);
        }
        inventory << "{\"path\":" << quoted(name) << ",\"inode\":" << oid
                  << ",\"mode\":" << ino.mode << ",\"uid\":" << ino.owner
                  << ",\"gid\":" << ino.group << ",\"bsd_flags\":" << ino.bsd_flags
                  << ",\"mtime_ns\":" << ino.mod_time << ",\"size\":" << length
                  << ",\"link\":" << quoted(link) << ",\"xattrs\":[";
        std::vector<std::string> names;
        require(dir.ListAttributes(names, oid), "list xattrs " + name);
        bool first = true;
        for (const auto &a : names) {
            // These attributes describe the original physical representation. The formatter
            // generates new compression records for the decoded file bytes and symlink target.
            if (a == "com.apple.decmpfs" || a == "com.apple.ResourceFork" ||
                a == "com.apple.fs.symlink") continue;
            std::vector<uint8_t> data;
            require(dir.GetAttribute(data, oid, a.c_str()), "read xattr " + a);
            std::string file = std::to_string(xindex++) + ".bin";
            std::ofstream f(attrs / file, std::ios::binary);
            if (!data.empty()) f.write(reinterpret_cast<const char *>(data.data()), data.size());
            f.close();
            require(bool(f), "write xattr " + a);
            if (!first) inventory << ',';
            first = false;
            inventory << "{\"name\":" << quoted(a) << ",\"file\":" << quoted(file)
                      << ",\"bytes\":" << data.size() << '}';
        }
        inventory << "]}\n";
        require(bool(inventory), "write inventory");
        count++;
        if (count % 5000 == 0)
            std::cerr << "export: " << count << " entries, " << bytes << " file bytes\n";
        if (kind == S_IFDIR) {
            std::vector<ApfsDir::DirRec> children;
            require(dir.ListDirectory(children, oid), "list " + name);
            std::sort(children.begin(), children.end(), [](const auto &a, const auto &b) {
                return a.name < b.name;
            });
            for (const auto &child : children) {
                require(!child.name.empty() && child.name != "." && child.name != ".." &&
                        child.name.find('/') == std::string::npos &&
                        child.name.find('\0') == std::string::npos, "unsafe source name");
                visit(child.file_id, name.empty() ? child.name : name + '/' + child.name, depth + 1);
            }
            ancestors.erase(oid);
        }
        // Host files stay readable and immutable; the inventory carries the actual Darwin mode,
        // ownership and flags. It is applied to the image, independently of host uid namespaces.
        if (kind == S_IFDIR) fs::permissions(path, fs::perms::owner_all | fs::perms::group_read |
                                           fs::perms::group_exec | fs::perms::others_read |
                                           fs::perms::others_exec);
        if (kind == S_IFREG) fs::permissions(path, fs::perms::owner_read | fs::perms::group_read |
                                           fs::perms::others_read);
    }

public:
    Exporter(ApfsVolume &volume, const fs::path &output) : dir(volume), root(output / "root"),
        attrs(output / "xattrs"), inventory(output / "metadata.jsonl") {
        require(bool(inventory), "create metadata inventory");
        fs::create_directories(root);
        fs::create_directories(attrs);
    }
    void run() {
        visit(ROOT_DIR_INO_NUM, "", 0);
        inventory.close();
        require(bool(inventory), "close metadata inventory");
        std::cerr << "export complete: " << count << " entries, " << bytes << " file bytes\n";
    }
};

int main(int argc, char **argv) {
    try {
        require(argc == 3, "usage: apfs-export SOURCE.dmg NEW-DIRECTORY");
        struct stat st;
        require(lstat(argv[1], &st) == 0 && S_ISREG(st.st_mode), "source must be a regular image file");
        require(!fs::exists(argv[2]), "output already exists");
        fs::create_directories(argv[2]);
        std::unique_ptr<Device> device(Device::OpenDevice(argv[1]));
        require(bool(device), "open read-only source image");
        uint64_t offset = 0, length = device->GetSize();
        GptPartitionMap gpt;
        if (gpt.LoadAndVerify(*device)) {
            auto part = gpt.FindFirstAPFSPartition();
            require(part != -1 && gpt.GetPartitionOffsetAndSize(part, offset, length), "APFS partition");
        }
        ApfsContainer container(device.get(), offset, length);
        require(container.Init(), "read APFS container");
        std::unique_ptr<ApfsVolume> volume(container.GetVolume(0));
        require(bool(volume), "read APFS volume 0");
        Exporter(*volume, argv[2]).run();
        device->Close();
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "apfs-export: " << e.what() << '\n';
        return 1;
    }
}
