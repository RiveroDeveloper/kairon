#include "cowfs_metadata.hpp"

#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>

namespace cowfs {

std::string MetadataManager::escape_json(const std::string& text) {
    std::string out;
    for (const char c : text) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (static_cast<unsigned char>(c) < 0x20) {
            char code[8];
            std::snprintf(code, sizeof code, "\\u%04x", static_cast<unsigned>(c));
            out += code;
        } else {
            out += c;
        }
    }
    return out;
}

std::string MetadataManager::generate_metadata_json(COWFileSystem& fs) {
    std::ostringstream json;
    json << "{\n  \"filesystem\": {\n"
         << "    \"block_size\": " << fs.get_block_size() << ",\n"
         << "    \"total_memory_usage\": " << fs.get_total_memory_usage() << ",\n";

    // Contador de referencias por bloque; null si el bloque está libre.
    json << "    \"ref_counts\": [";
    const char* separator = "";
    for (const auto& block : fs.get_blocks()) {
        json << separator;
        if (block.is_used) json << block.ref_count;
        else json << "null";
        separator = ",";
    }
    json << "],\n    \"files\": [";

    std::vector<std::string> files;
    fs.list_files(files);
    separator = "\n";
    for (const auto& filename : files) {
        const fd_t fd = fs.open(filename, FileMode::READ);
        if (fd < 0) continue;
        const FileStatus status = fs.get_file_status(fd);
        json << separator << "      {\n"
             << "        \"name\": \"" << escape_json(filename) << "\",\n"
             << "        \"size\": " << status.current_size << ",\n"
             << "        \"current_version\": " << status.current_version << ",\n"
             << "        \"version_count\": " << fs.get_version_count(fd) << ",\n"
             << "        \"version_history\": [";
        const char* comma = "\n";
        for (const auto& version : fs.get_version_history(fd)) {
            json << comma << "          {"
                 << "\"version_number\": " << version.version_number
                 << ", \"prev_version\": " << version.prev_version
                 << ", \"size\": " << version.size
                 << ", \"timestamp\": \"" << escape_json(version.timestamp) << "\""
                 << ", \"delta_start\": " << version.delta_start
                 << ", \"delta_size\": " << version.delta_size
                 << ", \"blocks\": [";
            for (size_t i = 0; i < version.blocks.size(); ++i) json << (i ? "," : "") << version.blocks[i];
            json << "], \"lengths\": [";
            for (size_t i = 0; i < version.lengths.size(); ++i) json << (i ? "," : "") << version.lengths[i];
            json << "]}";
            comma = ",\n";
        }
        json << "\n        ]\n      }";
        separator = ",\n";
        fs.close(fd);
    }
    json << "\n    ]\n  }\n}";
    return json.str();
}

void MetadataManager::print_metadata(COWFileSystem& fs) {
    std::cout << "\nFile System Metadata (JSON format):\n" << generate_metadata_json(fs) << std::endl;
}

bool MetadataManager::save_metadata(COWFileSystem& fs, const std::string& version_label) {
    const std::string filename = "metadata_" + version_label + ".json";
    std::ofstream outfile(filename);
    outfile << generate_metadata_json(fs) << std::endl;
    if (!outfile) {
        std::cerr << "Failed to save metadata to " << filename << std::endl;
        return false;
    }
    return true;
}

bool MetadataManager::save_and_print_metadata(COWFileSystem& fs, const std::string& version_label) {
    print_metadata(fs);
    if (!save_metadata(fs, version_label)) return false;
    std::cout << "Metadata saved to metadata_" << version_label << ".json" << std::endl;
    return true;
}

}  // namespace cowfs
