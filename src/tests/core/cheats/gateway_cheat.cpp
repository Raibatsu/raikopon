// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <filesystem>
#include <fstream>
#include <iterator>
#include <catch2/catch_test_macros.hpp>
#include "core/cheats/cheat_base.h"
#include "core/cheats/gateway_cheat.h"

using Cheats::GatewayCheat;

TEST_CASE("Cheat lines are normalized or rejected", "[core][cheats]") {
    REQUIRE(GatewayCheat::NormalizeLine("0012abcd 000003e7") == "0012ABCD 000003E7");
    REQUIRE(GatewayCheat::NormalizeLine(" 0012ABCD000003E7\r\n") == "0012ABCD 000003E7");
    REQUIRE_FALSE(GatewayCheat::NormalizeLine("0012ABCD 000003E"));
    REQUIRE_FALSE(GatewayCheat::NormalizeLine("0012ABCG 000003E7"));
    REQUIRE_FALSE(GatewayCheat::NormalizeLine(""));
}

TEST_CASE("Cheat files keep names, comments and enabled state", "[core][cheats]") {
    const auto path = std::filesystem::temp_directory_path() / "azahar_cheat_test.txt";
    std::ofstream(path) << "[Heading]\n*citra_enabled\n\n[First]\n*note one\n*note two\n"
                           "00100000 00000001\n\n[Second]\r\n*citra_enabled\r\n00100004 00000002\r\n";
    std::string saved;
    for (int pass = 0; pass < 3; ++pass) {
        const auto cheats = GatewayCheat::LoadFile(path.string());
        REQUIRE(cheats.size() == 2);
        REQUIRE(cheats[0]->GetName() == "First");
        REQUIRE_FALSE(cheats[0]->IsEnabled());
        REQUIRE(cheats[0]->GetComments() == "note one\nnote two\n");
        REQUIRE(cheats[1]->GetName() == "Second");
        REQUIRE(cheats[1]->IsEnabled());
        std::string text;
        for (const auto& cheat : cheats) {
            text += cheat->ToString();
        }
        REQUIRE((pass == 0 || text == saved));
        saved = text;
        std::ofstream(path) << text;
    }
    std::filesystem::remove(path);
}
