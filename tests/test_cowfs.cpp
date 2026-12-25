// Pruebas del sistema de archivos. Sin dependencias: `make test`.
#include "../cowfs.hpp"
#include "../cowfs_metadata.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <stdexcept>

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

bool change(COWFileSystem& fs, const std::string& name, size_t version, bool rollback) {
    const fd_t fd = fs.open(name, FileMode::WRITE);
    const bool ok = rollback ? fs.rollback_to_version(fd, version) : fs.revert_to_version(fd, version);
    fs.close(fd);
    return ok;
}

size_t orphans(const COWFileSystem& fs) {
    size_t total = 0;
    for (const auto& b : fs.get_blocks()) total += b.is_used && b.ref_count == 0;
    return total;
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

template <typename Error>
bool throws(const std::function<void()>& action) {
    try {
        action();
    } catch (const Error&) {
        return true;
    }
    return false;
}

std::string slurp(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
void spit(const std::string& path, const std::string& bytes) {
    std::ofstream(path, std::ios::binary) << bytes;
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

void reverts_without_losing_versions() {
    COWFileSystem fs(DISK, 32 * 8, 8);
    for (const char* text : {"one", "two", "three"}) save(fs, "a", text);
    CHECK(change(fs, "a", 1, false));
    CHECK(load(fs, "a") == "one");
    CHECK(history(fs, "a").size() == 3);
    CHECK(save(fs, "a", "four"));
    CHECK(history(fs, "a").back().version_number == 4);
    CHECK(history(fs, "a").back().prev_version == 1);
    CHECK(load(fs, "a", 3) == "three");
    CHECK(!change(fs, "a", 0, false) && !change(fs, "a", 9, false));

    const fd_t reader = fs.open("a", FileMode::READ);
    CHECK(!fs.revert_to_version(reader, 1) && !fs.rollback_to_version(reader, 1));
    CHECK(!fs.get_file_status(reader).is_modified);
    fs.close(reader);
    CHECK(consistent(fs));
}

void rolls_back_and_collects() {
    COWFileSystem fs(DISK, 32 * 8, 8);
    save(fs, "a", "AAAAAAAABBBBBBBB");
    save(fs, "a", "AAAAAAAACCCCCCCC");
    save(fs, "a", "AAAAAAAADDDDDDDD");
    CHECK(change(fs, "a", 1, true));
    CHECK(load(fs, "a") == "AAAAAAAABBBBBBBB");
    CHECK(history(fs, "a").size() == 1);
    CHECK(fs.get_blocks()[history(fs, "a")[0].blocks[0]].ref_count == 1);
    CHECK(orphans(fs) == 2 && fs.get_total_memory_usage() == 4 * 8);
    fs.garbage_collect();
    CHECK(orphans(fs) == 0 && fs.get_total_memory_usage() == 2 * 8);
    CHECK(load(fs, "a") == "AAAAAAAABBBBBBBB");
    fs.garbage_collect();  // Repetirla no debe duplicar bloques libres
    save(fs, "b", std::string(30 * 8, 'b'));
    CHECK(load(fs, "b") == std::string(30 * 8, 'b'));
    CHECK(load(fs, "a") == "AAAAAAAABBBBBBBB");
    CHECK(consistent(fs));
}

void handles_a_full_disk() {
    COWFileSystem fs(DISK, 4 * 8, 8);
    CHECK(save(fs, "a", "AAAAAAAABBBBBBBB"));
    CHECK(!save(fs, "a", "XXXXXXXXYYYYYYYYZZZZZZZZ"));
    CHECK(load(fs, "a") == "AAAAAAAABBBBBBBB" && history(fs, "a").size() == 1);
    CHECK(fs.get_total_memory_usage() == 2 * 8);
    CHECK(!save(fs, "b", std::string(33, 'x')));
    CHECK(save(fs, "a", "CCCCCCCCDDDDDDDD"));
    CHECK(change(fs, "a", 1, true));
    CHECK(save(fs, "a", "EEEEEEEEFFFFFFFF"));  // Recolecta sola al faltar espacio
    CHECK(load(fs, "a") == "EEEEEEEEFFFFFFFF" && load(fs, "a", 1) == "AAAAAAAABBBBBBBB");
    CHECK(consistent(fs));
}

void validates_names_and_descriptors() {
    COWFileSystem fs(DISK, 8 * 8, 8);
    CHECK(fs.create("") == -1);
    CHECK(fs.create(std::string(MAX_FILENAME_LENGTH + 1, 'n')) == -1);
    const std::string longest(MAX_FILENAME_LENGTH, 'n');
    const fd_t fd = fs.create(longest);
    CHECK(fd >= 0 && fs.create(longest) == -1);
    CHECK(!fs.remove(longest));  // Abierto
    CHECK(fs.close(fd) == 0 && fs.close(fd) == -1);
    CHECK(fs.remove(longest) && !fs.remove(longest));

    char byte = 0;
    CHECK(fs.read(-1, &byte, 1) == -1 && fs.read(5000, &byte, 1) == -1 && fs.write(3, &byte, 1) == -1);
    CHECK(fs.open("missing", FileMode::READ) == -1 && fs.open("missing", FileMode::WRITE) == -1);
    CHECK(fs.get_version_history(-1).empty() && fs.get_file_size(-1) == 0);

    save(fs, "a", "abc");
    const fd_t reader = fs.open("a", FileMode::READ);
    CHECK(fs.write(reader, "x", 1) == -1 && fs.write(reader, nullptr, 1) == -1);
    CHECK(fs.read(reader, &byte, 1) == 1 && byte == 'a');
    CHECK(fs.read(reader, &byte, 1) == 1 && byte == 'b');
    save(fs, "a", "z");  // El lector queda más allá del final
    CHECK(fs.read(reader, &byte, 1) == 0);
    fs.close(reader);
}

void respects_the_file_limit() {
    COWFileSystem fs(DISK, 8 * 8, 8);
    for (size_t i = 0; i < MAX_FILES; ++i) {
        const fd_t fd = fs.create("f" + std::to_string(i));
        if (fd < 0) { CHECK(fd >= 0); break; }
        fs.close(fd);
    }
    CHECK(fs.create("extra") == -1);
    CHECK(fs.remove("f7") && save(fs, "extra", "ok") && load(fs, "extra") == "ok");
}

void survives_a_restart() {
    {
        COWFileSystem fs(DISK, 32 * 8, 8);
        save(fs, "a", "AAAAAAAABBBBBBBB");
        save(fs, "a", "AAAAAAAACCCCCCCC");
        save(fs, "a", "AAAAAAAADDDDDDDD");
        change(fs, "a", 2, true);
        change(fs, "a", 1, false);
        save(fs, "b", std::string("\0\x01\xff", 3));
        fs.close(fs.create("empty"));
    }
    COWFileSystem fs(DISK, 32 * 8, 8);
    CHECK(load(fs, "a") == "AAAAAAAABBBBBBBB" && load(fs, "a", 2) == "AAAAAAAACCCCCCCC");
    CHECK(load(fs, "b") == std::string("\0\x01\xff", 3) && load(fs, "empty").empty());
    CHECK(orphans(fs) == 0 && fs.get_total_memory_usage() == 4 * 8);
    CHECK(save(fs, "c", std::string(28 * 8, 'c')) && !save(fs, "d", "d"));
    CHECK(load(fs, "a", 2) == "AAAAAAAACCCCCCCC" && consistent(fs));
}

void rejects_bad_images() {
    {
        COWFileSystem fs(DISK, 32 * 8, 8);
        save(fs, "a", "AAAAAAAABBBBBBBB");
        save(fs, "a", "AAAAAAAACCCCCCCC");
    }
    const std::string good = slurp(DISK);
    const auto opens = [] { COWFileSystem fs(DISK, 32 * 8, 8); };
    CHECK(throws<std::runtime_error>([] { COWFileSystem fs(DISK, 64 * 8, 8); }));
    CHECK(throws<std::invalid_argument>([] { COWFileSystem fs(DISK, 7, 8); }));
    CHECK(throws<std::invalid_argument>([] { COWFileSystem fs(DISK, 7, 0); }));
    CHECK(throws<std::runtime_error>([] { COWFileSystem fs("missing-dir/disk", 64, 8); }));
    for (size_t i = 0; i < good.size(); ++i) {
        std::string bad = good;
        bad[i] = static_cast<char>(bad[i] ^ 0x41);
        spit(DISK, bad);
        if (!throws<std::runtime_error>(opens)) { CHECK(!"accepted a damaged image"); break; }
        spit(DISK, good.substr(0, i));
        if (i > 0 && !throws<std::runtime_error>(opens)) { CHECK(!"accepted a truncated image"); break; }
    }
    // Una imagen que no se puede abrir nunca se sobrescribe.
    spit(DISK, "not a disk");
    CHECK(throws<std::runtime_error>(opens) && slurp(DISK) == "not a disk");
    spit(DISK, good);
    CHECK(!throws<std::runtime_error>(opens));
}

void escapes_metadata() {
    COWFileSystem fs(DISK, 8 * 8, 8);
    save(fs, "a\"b\\c\n", "x");
    const std::string json = MetadataManager::generate_metadata_json(fs);
    CHECK(json.find("a\\\"b\\\\c\\u000a") != std::string::npos);
}

// Miles de operaciones al azar comparadas con un modelo trivial en memoria.
void matches_a_simple_model() {
    struct Model { std::vector<std::string> versions; size_t current = 0; };
    std::mt19937 random(20260101);
    const auto pick = [&](size_t n) { return static_cast<size_t>(random() % n); };
    std::map<std::string, Model> model;
    auto fs = std::make_unique<COWFileSystem>(DISK, 60 * 8, 8);
    size_t full = 0;

    for (int step = 0; step < 6000 && failures == 0; ++step) {
        const std::string name(1, static_cast<char>('a' + pick(4)));
        const auto found = model.find(name);
        const size_t action = pick(20);
        if (action < 12) {
            std::string text = found != model.end() && found->second.current
                                   ? found->second.versions[found->second.current - 1] : "";
            const size_t at = pick(text.size() + 1);
            if (pick(3) == 0) text.erase(at, pick(20));
            else if (pick(2) && at < text.size()) text[at] = static_cast<char>('A' + pick(26));
            else text.insert(at, std::string(pick(30), static_cast<char>('A' + pick(26))));
            const bool ok = save(*fs, name, text);
            Model& m = model[name];
            const std::string before = m.current ? m.versions[m.current - 1] : "";
            if (!ok) ++full;
            else if (text != before) {
                m.versions.push_back(text);
                m.current = m.versions.size();
            }
        } else if (action < 17 && found != model.end() && found->second.current) {
            Model& m = found->second;
            const size_t target = 1 + pick(m.versions.size());
            const bool rollback = pick(3) > 0;
            CHECK(change(*fs, name, target, rollback));
            m.current = target;
            if (rollback) m.versions.resize(target);
        } else if (action == 17) {
            CHECK(fs->remove(name) == (found != model.end()));
            model.erase(name);
        } else if (action == 18) {
            fs->garbage_collect();
            CHECK(orphans(*fs) == 0);
        } else if (action == 19) {
            fs.reset();
            fs = std::make_unique<COWFileSystem>(DISK, 60 * 8, 8);
        }
        CHECK(consistent(*fs));
        for (const auto& [file, m] : model) {
            CHECK(load(*fs, file) == (m.current ? m.versions[m.current - 1] : ""));
            CHECK(history(*fs, file).size() == m.versions.size());
            for (size_t v = 1; v <= m.versions.size(); ++v) CHECK(load(*fs, file, v) == m.versions[v - 1]);
        }
    }
    CHECK(full > 0);  // La prueba también debe pasar por el disco lleno
}

}  // namespace

int main() {
    const std::pair<const char*, void (*)()> tests[] = {
        {"keeps every version readable", keeps_every_version_readable},
        {"copies only changed blocks", copies_only_changed_blocks},
        {"insertions copy only their block", insertions_copy_only_their_block},
        {"reports deltas", reports_deltas},
        {"reverts without losing versions", reverts_without_losing_versions},
        {"rolls back and collects", rolls_back_and_collects},
        {"handles a full disk", handles_a_full_disk},
        {"validates names and descriptors", validates_names_and_descriptors},
        {"respects the file limit", respects_the_file_limit},
        {"survives a restart", survives_a_restart},
        {"rejects bad images", rejects_bad_images},
        {"escapes metadata", escapes_metadata},
        {"matches a simple model", matches_a_simple_model},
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
