// Pruebas del sistema de archivos. Sin dependencias: `make test`.
#include "../cowfs.hpp"

#include <cstdio>
#include <iostream>
#include <string>

using namespace cowfs;

namespace {

int failures = 0;
#define CHECK(condition)                                                              \
    do {                                                                              \
        if (!(condition)) {                                                           \
            ++failures;                                                               \
            std::cout << "  FAIL " << __FILE__ << ":" << __LINE__ << "  " #condition << "\n"; \
        }                                                                             \
    } while (0)

const std::string DISK = "test_disk.dat";

bool save(COWFileSystem& fs, const std::string& name, const std::string& text) {
    const fd_t fd = fs.open(name, FileMode::CREATE);
    const ssize_t written = fs.write(fd, text.data(), text.size());
    fs.close(fd);
    return written == static_cast<ssize_t>(text.size());
}

std::string load(COWFileSystem& fs, const std::string& name) {
    const fd_t fd = fs.open(name, FileMode::READ);
    std::string text(fs.get_file_size(fd) + 10, '?');
    const ssize_t count = fs.read(fd, text.data(), text.size());
    fs.close(fd);
    return count < 0 ? "<error>" : text.substr(0, static_cast<size_t>(count));
}

std::string load(COWFileSystem& fs, const std::string& name, size_t version) {
    const fd_t fd = fs.open(name, FileMode::READ);
    std::vector<uint8_t> bytes;
    const bool ok = fs.read_version(fd, version, bytes);
    fs.close(fd);
    return ok ? std::string(bytes.begin(), bytes.end()) : "<error>";
}

std::vector<VersionInfo> history(COWFileSystem& fs, const std::string& name) {
    const fd_t fd = fs.open(name, FileMode::READ);
    auto versions = fs.get_version_history(fd);
    fs.close(fd);
    return versions;
}

// Los contadores deben coincidir siempre con los mapas de las versiones.
bool consistent(COWFileSystem& fs) {
    std::vector<size_t> refs(fs.get_blocks().size(), 0);
    std::vector<std::string> files;
    fs.list_files(files);
    for (const auto& name : files) {
        for (const auto& v : history(fs, name)) {
            size_t total = 0;
            for (size_t length : v.lengths) {
                if (length == 0 || length > fs.get_block_size()) return false;
                total += length;
            }
            if (total != v.size || v.blocks.size() != v.lengths.size()) return false;
            for (size_t b : v.blocks) ++refs[b];
        }
    }
    for (size_t i = 0; i < refs.size(); ++i) {
        const Block& b = fs.get_blocks()[i];
        if (b.ref_count != refs[i] || (refs[i] > 0 && !b.is_used)) return false;
    }
    return true;
}

// ----------------------------------------------------------------------------

void keeps_every_version_readable() {
    COWFileSystem fs(DISK, 64 * 16, 16);
    CHECK(save(fs, "a", "Hello, world!"));
    CHECK(save(fs, "a", "Hello, WORLD!"));  // Antes se leía "WORLD!"
    CHECK(load(fs, "a") == "Hello, WORLD!");
    CHECK(load(fs, "a", 1) == "Hello, world!");
    CHECK(save(fs, "a", "Hello"));          // Antes el recorte se ignoraba
    CHECK(load(fs, "a") == "Hello");
    CHECK(save(fs, "a", ""));
    CHECK(load(fs, "a").empty());
    CHECK(history(fs, "a").size() == 4);
    CHECK(history(fs, "a").back().block_index == NO_BLOCK);
    CHECK(save(fs, "a", ""));               // Sin cambios no hay versión
    CHECK(history(fs, "a").size() == 4);
    CHECK(consistent(fs));
}

void copies_only_changed_blocks() {
    COWFileSystem fs(DISK, 32 * 8, 8);
    save(fs, "a", "AAAAAAAABBBBBBBBCCCCCCCC");
    save(fs, "a", "AAAAAAAABBBBxBBBCCCCCCCC");
    const auto v = history(fs, "a");
    CHECK(v[0].blocks[0] == v[1].blocks[0]);
    CHECK(v[0].blocks[1] != v[1].blocks[1]);
    CHECK(v[0].blocks[2] == v[1].blocks[2]);
    CHECK(fs.get_blocks()[v[0].blocks[0]].ref_count == 2);
    CHECK(fs.get_blocks()[v[0].blocks[1]].ref_count == 1);
    CHECK(fs.get_total_memory_usage() == 4 * 8);
    CHECK(v[1].delta_start == 12 && v[1].delta_size == 1);

    const std::string draft = "AAAAAAAABBBBxBBBzz";
    const fd_t fd = fs.open("a", FileMode::READ);
    const auto preview = fs.preview_write(fd, 2, draft.data(), draft.size()).blocks;
    CHECK((preview == std::vector<size_t>{v[1].blocks[0], v[1].blocks[1], NO_BLOCK}));
    CHECK(fs.preview_write(fd, 1, draft.data(), draft.size()).blocks[1] == NO_BLOCK);
    CHECK(fs.get_version_count(fd) == 2 && fs.get_total_memory_usage() == 4 * 8);
    fs.close(fd);
}

void insertions_copy_only_their_block() {
    COWFileSystem fs(DISK, 32 * 8, 8);
    save(fs, "a", "AAAAAAAABBBBBBBBCCCCCCCCDDDDDDDD");
    save(fs, "a", "AAAAAAAABBBxxBBBBBCCCCCCCCDDDDDDDD");
    auto v = history(fs, "a");
    CHECK(load(fs, "a") == "AAAAAAAABBBxxBBBBBCCCCCCCCDDDDDDDD");
    CHECK(v[1].blocks.size() == 5);
    CHECK(v[1].blocks[0] == v[0].blocks[0] && v[1].blocks[3] == v[0].blocks[2] && v[1].blocks[4] == v[0].blocks[3]);
    CHECK((v[1].lengths == std::vector<size_t>{8, 8, 2, 8, 8}));
    save(fs, "a", "AAAAAAAACCCCCCCCDDDDDDDD");  // Un borrado no copia nada
    v = history(fs, "a");
    CHECK((v[2].blocks == std::vector<size_t>{v[0].blocks[0], v[0].blocks[2], v[0].blocks[3]}));
    CHECK(fs.get_total_memory_usage() == 6 * 8);

    // Escribir letra a letra no debe dejar un bloque por letra.
    std::string text = "0123456789abcdef";
    COWFileSystem other(DISK + "2", 4096 * 8, 8);
    for (int i = 0; i < 60; ++i) {
        text.insert(5, "z");
        CHECK(save(other, "b", text));
    }
    CHECK(load(other, "b") == text && history(other, "b").back().blocks.size() <= 20);
}

void reports_deltas() {
    COWFileSystem fs(DISK, 32 * 8, 8);
    const auto delta = [&](const std::string& text) {
        save(fs, "a", text);
        const auto v = history(fs, "a").back();
        return std::make_pair(v.delta_start, v.delta_size);
    };
    CHECK(delta("abcdef") == std::make_pair(size_t{0}, size_t{6}));
    CHECK(delta("abcdefgh") == std::make_pair(size_t{6}, size_t{2}));
    CHECK(delta("abgh") == std::make_pair(size_t{2}, size_t{0}));    // Borrado en medio
    CHECK(delta("abXYgh") == std::make_pair(size_t{2}, size_t{2}));
    CHECK(delta("aaXYgh") == std::make_pair(size_t{1}, size_t{1}));
}

}  // namespace

int main() {
    const std::pair<const char*, void (*)()> tests[] = {
        {"keeps every version readable", keeps_every_version_readable},
        {"copies only changed blocks", copies_only_changed_blocks},
        {"insertions copy only their block", insertions_copy_only_their_block},
        {"reports deltas", reports_deltas},
    };
    std::cerr.setstate(std::ios::failbit);  // Los errores provocados no ensucian la salida
    for (const auto& [name, test] : tests) {
        std::remove(DISK.c_str());
        const int before = failures;
        try {
            test();
        } catch (const std::exception& e) {
            ++failures;
            std::cout << "  FAIL unexpected exception: " << e.what() << "\n";
        }
        std::cout << (failures == before ? "ok    " : "FAIL  ") << name << "\n";
    }
    std::remove(DISK.c_str());
    std::remove((DISK + "2").c_str());
    std::cout << (failures ? "\nSome tests failed\n" : "\nAll tests passed\n");
    return failures ? 1 : 0;
}
