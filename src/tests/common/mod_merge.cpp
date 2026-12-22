// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <filesystem>
#include <fstream>
#include <iterator>
#include <catch2/catch_test_macros.hpp>
#include "common/mod_merge.h"

namespace fs = std::filesystem;

namespace {

struct TempDir {
    fs::path root = fs::temp_directory_path() / "azahar_mod_merge_test";
    TempDir() {
        fs::remove_all(root);
        fs::create_directories(root);
    }
    ~TempDir() {
        fs::remove_all(root);
    }
    void Put(const std::string& relative, const std::string& text) {
        const fs::path path = root / relative;
        fs::create_directories(path.parent_path());
        std::ofstream(path) << text;
    }
    std::string Get(const std::string& relative) {
        std::ifstream file(root / relative);
        if (!file) {
            return "<missing>";
        }
        return {std::istreambuf_iterator<char>(file), {}};
    }
};

} // namespace

TEST_CASE("Standard mod layout is not listed as named mods", "[common][mods]") {
    TempDir dir;
    dir.Put("title/romfs/a.bin", "a");
    dir.Put("title/exefs/code.ips", "p");
    dir.Put("title/RomFS_ext/b.bin", "b");
    REQUIRE(Common::ModMerge::ListNamedMods(dir.root.string() + "/title/").empty());
    dir.Put("title/Zed/romfs/a.bin", "z");
    dir.Put("title/alpha/romfs/a.bin", "x");
    REQUIRE(Common::ModMerge::ListNamedMods(dir.root.string() + "/title/") ==
            std::vector<std::string>{"alpha", "Zed"});
}

TEST_CASE("Named mods are staged with the first one winning", "[common][mods]") {
    TempDir dir;
    const std::string mods = dir.root.string() + "/title/";
    const std::string out = dir.root.string() + "/out/";
    dir.Put("title/A/romfs/same.bin", "from A");
    dir.Put("title/A/romfs/sub/only_a.bin", "only A");
    dir.Put("title/B/romfs/same.bin", "from B");
    dir.Put("title/B/exefs/code.ips", "patch B");
    dir.Put("title/romfs/same.bin", "loose");
    dir.Put("title/romfs/loose.bin", "loose");
    dir.Put("title/exheader.bin", "ex");

    REQUIRE(Common::ModMerge::BuildStaging(mods, {"A", "B"}, out));
    REQUIRE(dir.Get("out/romfs/same.bin") == "from A");
    REQUIRE(dir.Get("out/romfs/sub/only_a.bin") == "only A");
    REQUIRE(dir.Get("out/exefs/code.ips") == "patch B");
    REQUIRE(dir.Get("out/romfs/loose.bin") == "loose");
    REQUIRE(dir.Get("out/exheader.bin") == "ex");

    REQUIRE(Common::ModMerge::BuildStaging(mods, {"B"}, out));
    REQUIRE(dir.Get("out/romfs/same.bin") == "from B");
    REQUIRE(dir.Get("out/romfs/sub/only_a.bin") == "<missing>");

    dir.Put("title/B/romfs/same.bin", "from B, updated");
    REQUIRE(Common::ModMerge::BuildStaging(mods, {"B"}, out));
    REQUIRE(dir.Get("out/romfs/same.bin") == "from B, updated");

    REQUIRE(Common::ModMerge::BuildStaging(mods, {}, out));
    REQUIRE(dir.Get("out/romfs/same.bin") == "loose");
    REQUIRE(dir.Get("out/exefs/code.ips") == "<missing>");
}

TEST_CASE("Plugins are listed by name and can be turned off", "[common][mods]") {
    const auto root = std::filesystem::temp_directory_path() / "azahar_plugin_list_test";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "folder.3gx");
    for (const char* name : {"b.3gx", "A.3GX", "._b.3gx", "notes.txt"}) {
        std::ofstream(root / name) << "x";
    }
    REQUIRE(Common::ModMerge::ListPlugins(root.string() + "/") ==
            std::vector<std::string>{"A.3GX", "b.3gx"});
    REQUIRE(Common::ModMerge::ListPlugins(root.string() + "/missing/").empty());

    Common::ModMerge::SetDisabledPlugins({"b.3gx"});
    REQUIRE(Common::ModMerge::IsPluginDisabled("b.3gx"));
    REQUIRE_FALSE(Common::ModMerge::IsPluginDisabled("A.3GX"));
    Common::ModMerge::SetDisabledPlugins({});
    REQUIRE_FALSE(Common::ModMerge::IsPluginDisabled("b.3gx"));
    std::filesystem::remove_all(root);
}
