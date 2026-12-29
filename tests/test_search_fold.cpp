// The profession window's search folding by the client's language.
#include <catch_amalgamated.hpp>

#include "core/search_fold.hpp"

#include <string>

using wowee::core::searchFold;
using wowee::core::searchLowerUnit;

TEST_CASE("the letters lowered", "[search_fold]") {
    CHECK(searchLowerUnit('A') == 'a');
    CHECK(searchLowerUnit('z') == 'z');
    CHECK(searchLowerUnit(0xC4) == 0xE4);   // Ä
    CHECK(searchLowerUnit(0xDC) == 0xFC);   // Ü
    CHECK(searchLowerUnit(0xD7) == 0xF7);   // the multiplication sign, as the client has it
    CHECK(searchLowerUnit(0xDF) == 0xDF);   // ß stays
    CHECK(searchLowerUnit(0x152) == 0x153); // Œ
    CHECK(searchLowerUnit(0x410) == 0x430); // А
    CHECK(searchLowerUnit(0x401) == 0x451); // Ё
    CHECK(searchLowerUnit(0x100) == 0x100); // Ā: not the client's
}

TEST_CASE("deDE: lower case and ß as ss", "[search_fold]") {
    CHECK(searchFold("Große Erzader", 3) == "grosse erzader");
    CHECK(searchFold("GEWÜRZ", 3) == "gewürz");
    CHECK(searchFold("gross", 3) == searchFold("groß", 3));
    // Umlauts are kept: 'Gewurz' does not find 'Gewürz'.
    CHECK(searchFold("Gewürz", 3).find(searchFold("gewurz", 3)) == std::string::npos);
}

TEST_CASE("enUS: lower case only", "[search_fold]") {
    CHECK(searchFold("Copper Bar", 0) == "copper bar");
    CHECK(searchFold("Straße", 0) == "straße");
    CHECK(searchFold("CAFÉ", 0) == "café");
}

TEST_CASE("koKR, zhCN, zhTW: as typed", "[search_fold]") {
    CHECK(searchFold("Copper 铜", 4) == "Copper 铜");
    CHECK(searchFold("ABC", 1) == "ABC");
    CHECK(searchFold("ABC", 5) == "ABC");
}

TEST_CASE("frFR: accents dropped, æ and œ spelled out", "[search_fold]") {
    CHECK(searchFold("Élixir de Bœuf", 2) == "elixir de boeuf");
    CHECK(searchFold("Château Âgé", 2) == "chateau age");
    CHECK(searchFold("Façade naïve où", 2) == "facade naive ou");
    CHECK(searchFold("Cæsar", 2) == "caesar");
    CHECK(searchFold("õ", 2) == "õ");   // not among the o's
}

TEST_CASE("esES, esMX: accents and ñ dropped", "[search_fold]") {
    CHECK(searchFold("Piñón Árbol Pingüino", 6) == "pinon arbol pinguino");
    CHECK(searchFold("CANCIÓN", 7) == "cancion");
}

TEST_CASE("ruRU: ё as е", "[search_fold]") {
    CHECK(searchFold("ЁЛКА", 8) == "елка");
    CHECK(searchFold("Медь", 8) == "медь");
}

TEST_CASE("only the first 512 units", "[search_fold]") {
    const std::string longText(600, 'A');
    CHECK(searchFold(longText, 0) == std::string(512, 'a'));
    // ß spelled out takes two places, the cut stays at 512.
    const std::string sharp = std::string(511, 'a') + "ßx";
    CHECK(searchFold(sharp, 3) == std::string(511, 'a') + "s");
    CHECK(searchFold("", 3).empty());
}
