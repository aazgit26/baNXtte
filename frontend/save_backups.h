#pragma once
#include <algorithm>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <string>
#include <vector>

// A copy of a save as it is now, in backups/ beside it, unless the last copy is the same. The last 8 are kept.
inline void BackupSave(const std::string& path)
{
    namespace fs = std::filesystem;
    const auto read = [](const std::string& name) {
        std::vector<char> data;
        FILE* f = fopen(name.c_str(), "rb");
        if (!f) return data;
        char part[16384];
        while (const size_t n = fread(part, 1, sizeof part, f)) data.insert(data.end(), part, part + n);
        if (ferror(f)) data.clear();
        fclose(f);
        return data;
    };
    const std::vector<char> data = read(path);
    if (data.empty()) return;
    const fs::path p(path);
    const fs::path dir = (p.has_parent_path() ? p.parent_path() : fs::path(".")) / "backups";
    const std::string stem = p.stem().string();
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec)
    {
        fprintf(stderr, "cannot make save backup folder %s\n", dir.string().c_str());
        return;
    }
    // (Named <save>-YYYYMMDD-HHMMSS.sav, so that their names sort by time.)
    std::vector<fs::path> kept;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
    {
        const std::string n = it->path().filename().string();
        if (n.size() == stem.size() + 20 && n.compare(0, stem.size() + 1, stem + "-") == 0 && it->path().extension() == ".sav")
            kept.push_back(it->path());
    }
    std::sort(kept.begin(), kept.end());
    if (!kept.empty() && read(kept.back().string()) == data) return;
    char when[32];
    const time_t now = time(nullptr);
    strftime(when, sizeof when, "%Y%m%d-%H%M%S", localtime(&now));
    const fs::path out = dir / (stem + "-" + when + ".sav");
    FILE* f = fopen(out.string().c_str(), "wb");
    if (!f || fwrite(data.data(), 1, data.size(), f) != data.size())
    {
        if (f) fclose(f);
        fprintf(stderr, "cannot write save backup %s\n", out.string().c_str());
        return;
    }
    fclose(f);
    fprintf(stderr, "[save] backup %s\n", out.string().c_str());
    kept.push_back(out);
    const size_t keep = 8;
    for (size_t i = 0; i + keep < kept.size(); i++) fs::remove(kept[i], ec);
}
