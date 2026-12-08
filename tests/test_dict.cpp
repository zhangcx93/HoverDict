#include "test_harness.h"

#include "common/i18n.h"
#include "common/utf8.h"
#include "dict/dict_downloader.h"
#include "dict/dict_manager.h"
#include "dict/hdict_reader.h"
#include "dict/lemmatizer.h"
#include "dict/mdx_reader.h"
#include "dict/phonetic_utils.h"
#include "dict/stardict_reader.h"

#include <miniz.h>
#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace hoverdict;

namespace {

void writeBE16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    b.push_back(static_cast<uint8_t>(v & 0xFF));
}
void writeBE32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    b.push_back(static_cast<uint8_t>(v & 0xFF));
}
void writeBE64(std::vector<uint8_t>& b, uint64_t v) {
    writeBE32(b, static_cast<uint32_t>(v >> 32));
    writeBE32(b, static_cast<uint32_t>(v & 0xFFFFFFFFu));
}

} // namespace

void testLemmatizer() {
    auto contains = [](const std::vector<std::string>& v, const std::string& target) {
        for (const auto& s : v) if (s == target) return true;
        return false;
    };
    EXPECT_TRUE(contains(generateLemmaCandidates("Running"), "run"));
    EXPECT_TRUE(contains(generateLemmaCandidates("children"), "child"));
    EXPECT_TRUE(contains(generateLemmaCandidates("went"), "go"));
    EXPECT_TRUE(contains(generateLemmaCandidates("studies"), "study"));
    EXPECT_TRUE(contains(generateLemmaCandidates("stopped"), "stop"));
    EXPECT_TRUE(contains(generateLemmaCandidates("making"), "make"));
    EXPECT_TRUE(contains(generateLemmaCandidates("happiest"), "happy"));
    EXPECT_TRUE(contains(generateLemmaCandidates("better"), "good"));
    EXPECT_TRUE(contains(generateLemmaCandidates("don't"), "do"));
}

void testStarDictAndMdxRoundTrip() {
    std::wstring base = tempTestDirW() + L"hoverdict_test_";

    // 1) StarDict round-trip (.ifo + .idx + .dict)
    {
        std::wstring ifo = base + L"sd.ifo";
        std::wstring idx = base + L"sd.idx";
        std::wstring dict = base + L"sd.dict";

        std::string def = "adj. fleeting; short-lived";
        {
            std::ofstream df(dict, std::ios::binary);
            df.write(def.data(), static_cast<std::streamsize>(def.size()));
        }
        {
            std::vector<uint8_t> ib;
            const char* w = "ephemeral";
            ib.insert(ib.end(), w, w + std::strlen(w) + 1);
            writeBE32(ib, 0);
            writeBE32(ib, static_cast<uint32_t>(def.size()));
            std::ofstream xf(idx, std::ios::binary);
            xf.write(reinterpret_cast<const char*>(ib.data()), static_cast<std::streamsize>(ib.size()));
        }
        {
            std::ofstream f(ifo);
            f << "StarDict's dict ifo file\nversion=2.4.2\nwordcount=1\nidxfilesize=18\n"
              << "bookname=UnitTestSD\nsametypesequence=m\n";
        }

        StarDictReader sd;
        EXPECT_TRUE(sd.open(ifo));
        DictEntry e;
        EXPECT_TRUE(sd.lookupExact("ephemeral", e));
        EXPECT_EQ(e.source, std::string("UnitTestSD"));
        EXPECT_TRUE(!e.senses.empty());
        EXPECT_EQ(e.senses[0].pos, std::string("adj."));

        DeleteFileW(ifo.c_str());
        DeleteFileW(idx.c_str());
        DeleteFileW(dict.c_str());
    }

    // 2) MDict v2.0 (.mdx) zlib round-trip (including @@@LINK redirect)
    {
        std::wstring mdxPath = base + L"test.mdx";
        auto zlibBlock = [](const std::vector<uint8_t>& raw) {
            mz_ulong cLen = mz_compressBound(static_cast<mz_ulong>(raw.size()));
            std::vector<uint8_t> comp(cLen);
            mz_compress(comp.data(), &cLen, raw.data(), static_cast<mz_ulong>(raw.size()));
            comp.resize(cLen);
            std::vector<uint8_t> blk;
            writeBE32(blk, 0x02000000u);
            writeBE32(blk, 0x00000000u);
            blk.insert(blk.end(), comp.begin(), comp.end());
            return blk;
        };

        std::wstring xmlW = L"<Dictionary GeneratedByEngineVersion=\"2.0\" Encoding=\"UTF-8\" Encrypted=\"0\" Title=\"UnitTestMDX\" />";
        std::vector<uint8_t> hdrBytes(xmlW.size() * 2);
        std::memcpy(hdrBytes.data(), xmlW.data(), hdrBytes.size());

        std::string rec0 = "<div>n. fleeting beauty</div>";
        std::string rec1 = "@@@LINK=ephemeral";
        std::vector<uint8_t> recRaw;
        recRaw.insert(recRaw.end(), rec0.begin(), rec0.end());
        recRaw.push_back(0);
        uint64_t rec1Off = recRaw.size();
        recRaw.insert(recRaw.end(), rec1.begin(), rec1.end());
        recRaw.push_back(0);
        auto recBlk = zlibBlock(recRaw);

        std::vector<uint8_t> kbRaw;
        writeBE64(kbRaw, 0);
        for (char c : std::string("ephemeral")) kbRaw.push_back(static_cast<uint8_t>(c));
        kbRaw.push_back(0);
        writeBE64(kbRaw, rec1Off);
        for (char c : std::string("ephemera")) kbRaw.push_back(static_cast<uint8_t>(c));
        kbRaw.push_back(0);
        auto kbComp = zlibBlock(kbRaw);

        std::vector<uint8_t> kbiRaw;
        writeBE64(kbiRaw, 2);
        writeBE16(kbiRaw, 9);
        for (char c : std::string("ephemeral")) kbiRaw.push_back(static_cast<uint8_t>(c));
        kbiRaw.push_back(0);
        writeBE16(kbiRaw, 8);
        for (char c : std::string("ephemera")) kbiRaw.push_back(static_cast<uint8_t>(c));
        kbiRaw.push_back(0);
        writeBE64(kbiRaw, kbComp.size());
        writeBE64(kbiRaw, kbRaw.size());
        auto kbiComp = zlibBlock(kbiRaw);

        std::vector<uint8_t> mdx;
        writeBE32(mdx, static_cast<uint32_t>(hdrBytes.size()));
        mdx.insert(mdx.end(), hdrBytes.begin(), hdrBytes.end());
        writeBE32(mdx, 0);

        writeBE64(mdx, 1);
        writeBE64(mdx, 2);
        writeBE64(mdx, kbiRaw.size());
        writeBE64(mdx, kbiComp.size());
        writeBE64(mdx, kbComp.size());
        writeBE32(mdx, 0);
        mdx.insert(mdx.end(), kbiComp.begin(), kbiComp.end());
        mdx.insert(mdx.end(), kbComp.begin(), kbComp.end());

        writeBE64(mdx, 1);
        writeBE64(mdx, 2);
        writeBE64(mdx, 16);
        writeBE64(mdx, recBlk.size());
        writeBE64(mdx, recBlk.size());
        writeBE64(mdx, recRaw.size());
        mdx.insert(mdx.end(), recBlk.begin(), recBlk.end());

        {
            std::ofstream mf(mdxPath, std::ios::binary);
            mf.write(reinterpret_cast<const char*>(mdx.data()), static_cast<std::streamsize>(mdx.size()));
        }

        MdxReader mr;
        EXPECT_TRUE(mr.open(mdxPath));
        DictEntry e;
        EXPECT_TRUE(mr.lookupExact("ephemera", e));
        EXPECT_EQ(e.source, std::string("UnitTestMDX"));
        EXPECT_TRUE(!e.senses.empty());
        EXPECT_EQ(e.senses[0].pos, std::string("n."));

        DeleteFileW(mdxPath.c_str());
    }
}

void testRealHdictIfPresent() {
#ifdef HOVERDICT_SOURCE_DIR
    std::string root = HOVERDICT_SOURCE_DIR;
#else
    std::string root = ".";
#endif
    std::string pathUtf8 = root + "/release/dicts/ecdict.hdict";
    if (GetFileAttributesW(utf8ToWide(pathUtf8).c_str()) == INVALID_FILE_ATTRIBUTES) {
        pathUtf8 = root + "/build/dicts/ecdict.hdict";
        if (GetFileAttributesW(utf8ToWide(pathUtf8).c_str()) == INVALID_FILE_ATTRIBUTES) return;
    }

    DictManager mgr;
    mgr.loadFromPaths({ pathUtf8 });
    auto info = mgr.loadedInfo();
    EXPECT_EQ(info.size(), static_cast<size_t>(1));
    EXPECT_TRUE(info[0].entries > 700000);

    const char* words[] = { "ephemeral", "ubiquitous", "running", "children", "went", "pragmatic", "resilient", "representations" };
    auto t0 = std::chrono::steady_clock::now();
    for (const char* w : words) {
        DictEntry e = mgr.lookup(w);
        EXPECT_TRUE(e.found);
        EXPECT_TRUE(!e.senses.empty() || !e.rawFallback.empty());
    }
    auto t1 = std::chrono::steady_clock::now();
    double avgUs = std::chrono::duration<double, std::micro>(t1 - t0).count() / std::size(words);
    std::cout << "Real ECDICT (" << info[0].entries << " entries) avg lookup: " << avgUs << " us\n";

    DictEntry reprE = mgr.lookup("representations");
    EXPECT_TRUE(reprE.found);
    EXPECT_EQ(reprE.lemma, std::string("representation"));
    EXPECT_TRUE(!reprE.tags.empty());
    DictEntry wentE = mgr.lookup("went");
    EXPECT_TRUE(wentE.found);
    EXPECT_EQ(wentE.lemma, std::string("go"));
    EXPECT_TRUE(wentE.senses.size() >= 2);

    std::atomic<bool> failed{ false };
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&]() {
            for (int i = 0; i < 400; ++i) {
                DictEntry e = mgr.lookup(words[i % std::size(words)]);
                if (!e.found) failed.store(true);
            }
        });
    }
    mgr.loadFromPaths({ pathUtf8 });
    for (auto& th : readers) th.join();
    EXPECT_TRUE(!failed.load());
}

void testDictDownloaderBuilders() {
    auto recEnTr = recommendedDictIdsForConfig({ "en" }, "Turkish");
    EXPECT_TRUE(!recEnTr.empty() && recEnTr[0] == "freedict-eng-tur");
    auto recEnZh = recommendedDictIdsForConfig({ "en" }, "Simplified Chinese");
    EXPECT_TRUE(!recEnZh.empty() && recEnZh[0] == "ecdict-compact");
    auto recZhEn = recommendedDictIdsForConfig({ "zh" }, "English");
    EXPECT_TRUE(!recZhEn.empty() && recZhEn[0] == "cc-cedict");
    auto recTrEn = recommendedDictIdsForConfig({ "tr" }, "English");
    EXPECT_TRUE(!recTrEn.empty() && recTrEn[0] == "freedict-tur-eng");

    std::wstring tmpDir = tempTestDirW();
    std::wstring csvPath = tmpDir + L"hoverdict_test_ecdict.csv";
    std::wstring ecHdict = tmpDir + L"hoverdict_test_ecdict.hdict";
    {
        std::ofstream ofs(csvPath, std::ios::binary);
        ofs << "word,phonetic,definition,translation,pos,collins,oxford,tag,bnc,frq,exchange,detail,audio\n";
        ofs << "resilient,r\xC9\xAA'z\xC9\xAAlj\xC9\x99nt,\"a. recovering readily from adversity\",\"a. \xE6\x9C\x89\xE5\xBC\xB9\xE6\x80\xA7\xE7\x9A\x84\\na. \xE6\x9C\x89\xE9\x9F\xA7\xE6\x80\xA7\xE7\x9A\x84\",a:100,3,1,toefl gre,5000,4000,,,\n";
    }
    std::string err;
    EXPECT_TRUE(buildHdictFromEcdictCsv(csvPath, ecHdict, true, nullptr, err));
    {
        HdictReader r;
        EXPECT_TRUE(r.open(ecHdict));
        DictEntry e;
        EXPECT_TRUE(r.lookupExact("resilient", e));
        EXPECT_TRUE(e.found);
        EXPECT_EQ(e.headword, std::string("resilient"));
        EXPECT_TRUE(!e.senses.empty());
        EXPECT_TRUE(!e.enSenses.empty());
        EXPECT_TRUE(e.enSenses[0].zh.find("recovering") != std::string::npos);
        EXPECT_TRUE(e.tags.find("TOEFL") != std::string::npos);
    }

    std::wstring ceHdict = tmpDir + L"hoverdict_test_cedict.hdict";
    std::string cedictSample =
        "# CC-CEDICT sample\n"
        "\xE7\xA5\x9E\xE7\xB6\x93\xE7\xB6\xB2\xE7\xB5\xA1 \xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C [shen2 jing1 wang3 luo4] /neural network/\n"
        "\xE5\xBB\xBA\xE6\xA8\xA1 \xE5\xBB\xBA\xE6\xA8\xA1 [jian4 mo2] /modeling/to build a model/\n"
        "\xE6\x97\x85\xE8\xA1\x8C \xE6\x97\x85\xE8\xA1\x8C [lu:3 xing2] /to travel/CL:\xE8\xB6\x9F[tang4],\xE6\xAC\xA1[ci4]/\n";
    EXPECT_TRUE(buildHdictFromCedictText(cedictSample, ceHdict, nullptr, err));
    {
        DictManager dm;
        dm.loadFromPaths({ wideToUtf8(ceHdict) });
        DictEntry simp = dm.lookup("\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C");
        EXPECT_TRUE(simp.found);
        EXPECT_EQ(simp.phonetic, std::string("sh\xC3\xA9n j\xC4\xABng w\xC7\x8Eng lu\xC3\xB2"));
        EXPECT_TRUE(!simp.senses.empty() && simp.senses[0].zh.find("neural network") != std::string::npos);
        EXPECT_TRUE(dm.lookup("\xE7\xA5\x9E\xE7\xB6\x93\xE7\xB6\xB2\xE7\xB5\xA1").found);

        DictEntry travel = dm.lookup("\xE6\x97\x85\xE8\xA1\x8C");
        EXPECT_TRUE(travel.found);
        EXPECT_EQ(travel.phonetic, std::string("l\xC7\x9A x\xC3\xADng"));
        EXPECT_TRUE(travel.senses.size() >= 2 && travel.senses[1].zh.find("[t\xC3\xA0ng]") != std::string::npos);
    }

    // Legacy on-disk CC-CEDICT .hdict read-time conversion + multi-dict phonetic borrowing
    std::wstring legacyCeHdict = tmpDir + L"hoverdict_test_legacy_ce.hdict";
    std::wstring noPhonDict = tmpDir + L"hoverdict_test_nophon.hdict";
    {
        std::vector<HdictRawEntry> legacyEntries = {
            { toLowerUtf8("\xE4\xB8\x80\xE4\xB8\x8B\xE5\x84\xBF"), "\xE4\xB8\x80\xE4\xB8\x8B\xE5\x84\xBF",
              "yi1 xia4 r5", "", "", "erhua form of \xE4\xB8\x80\xE4\xB8\x8B[yi1 xia4]", "" },
            { toLowerUtf8("\xE3\x80\x85"), "\xE3\x80\x85", "xx5", "", "", "iteration mark", "" }
        };
        EXPECT_TRUE(writeHdictFile(legacyCeHdict, "CC-CEDICT", std::move(legacyEntries), err));
        DictManager dmLegacy;
        dmLegacy.loadFromPaths({ wideToUtf8(legacyCeHdict) });
        DictEntry erhua = dmLegacy.lookup("\xE4\xB8\x80\xE4\xB8\x8B\xE5\x84\xBF");
        EXPECT_TRUE(erhua.found);
        EXPECT_EQ(erhua.phonetic, std::string("y\xC4\xAB xi\xC3\xA0r"));
        EXPECT_TRUE(!erhua.senses.empty() && erhua.senses[0].zh.find("[y\xC4\xAB xi\xC3\xA0]") != std::string::npos);
        DictEntry unk = dmLegacy.lookup("\xE3\x80\x85");
        EXPECT_TRUE(unk.found && unk.phonetic.empty());

        // Higher-priority dict lacks phonetic -> borrows from second dict
        std::vector<HdictRawEntry> noPhEntries = {
            { "resilient", "resilient", "", "", "", "direncli", "" }
        };
        EXPECT_TRUE(writeHdictFile(noPhonDict, "Custom-NoPhon", std::move(noPhEntries), err));
        DictManager dmMulti;
        dmMulti.loadFromPaths({ wideToUtf8(noPhonDict), wideToUtf8(ecHdict) });
        DictEntry borrowed = dmMulti.lookup("resilient");
        EXPECT_TRUE(borrowed.found);
        EXPECT_EQ(borrowed.source, std::string("Custom-NoPhon"));
        EXPECT_TRUE(!borrowed.phonetic.empty());
    }
    DeleteFileW(legacyCeHdict.c_str());
    DeleteFileW(noPhonDict.c_str());

    // Comprehensive Pinyin tone-mark conversion & multilingual phonetic display tests
    {
        EXPECT_EQ(convertNumberedPinyinToToneMarks("shen2 jing1 wang3 luo4", true), std::string("sh\xC3\xA9n j\xC4\xABng w\xC7\x8Eng lu\xC3\xB2"));
        EXPECT_EQ(convertNumberedPinyinToToneMarks("Zhong1 guo2", true), std::string("Zh\xC5\x8Dng gu\xC3\xB3"));
        EXPECT_EQ(convertNumberedPinyinToToneMarks("Ai4 yin1 si1 tan3", true), std::string("\xC3\x80i y\xC4\xABn s\xC4\xAB t\xC7\x8En"));
        EXPECT_EQ(convertNumberedPinyinToToneMarks("nu:3", true), std::string("n\xC7\x9A"));
        EXPECT_EQ(convertNumberedPinyinToToneMarks("lu:4", true), std::string("l\xC7\x9C"));
        EXPECT_EQ(convertNumberedPinyinToToneMarks("lu:e4", true), std::string("l\xC3\xBC\xC3\xA8"));
        EXPECT_EQ(convertNumberedPinyinToToneMarks("lv3", true), std::string("l\xC7\x9A"));
        EXPECT_EQ(convertNumberedPinyinToToneMarks("xue2 jue2 yue4", true), std::string("xu\xC3\xA9 ju\xC3\xA9 yu\xC3\xA8"));
        EXPECT_EQ(convertNumberedPinyinToToneMarks("liu2 shui3 dou1 qiong2", true), std::string("li\xC3\xBA shu\xC7\x90 d\xC5\x8Du qi\xC3\xB3ng"));
        EXPECT_EQ(convertNumberedPinyinToToneMarks("yi1 xia4 r5", true), std::string("y\xC4\xAB xi\xC3\xA0r"));
        EXPECT_EQ(convertNumberedPinyinToToneMarks("ba3 ba5", true), std::string("b\xC7\x8E ba"));
        EXPECT_EQ(convertNumberedPinyinToToneMarks("C pan2", true), std::string("C p\xC3\xA1n"));
        EXPECT_EQ(convertNumberedPinyinToToneMarks("yi1 bu4 zuo4 , er4 bu4 xiu1", true),
                  std::string("y\xC4\xAB b\xC3\xB9 zu\xC3\xB2, \xC3\xA8r b\xC3\xB9 xi\xC5\xAB"));
        EXPECT_EQ(convertNumberedPinyinToToneMarks("zhong1guo2", true), std::string("zh\xC5\x8Dnggu\xC3\xB3"));
        EXPECT_EQ(convertNumberedPinyinToToneMarks("Xi1'an1", true), std::string("X\xC4\xAB'\xC4\x81n"));
        EXPECT_EQ(convertNumberedPinyinToToneMarks("m2 n3 ng2 hm5", true), std::string("\xE1\xB8\xBF \xC5\x88 \xC5\x84g hm"));
        EXPECT_EQ(convertNumberedPinyinToToneMarks("xx5 xx5", true), std::string(""));

        // Non-Pinyin safety
        EXPECT_EQ(convertNumberedPinyinToToneMarks("CO2", false), std::string("CO2"));
        EXPECT_EQ(convertNumberedPinyinToToneMarks("H2O", false), std::string("H2O"));
        EXPECT_EQ(convertNumberedPinyinToToneMarks("MP3", false), std::string("MP3"));
        EXPECT_EQ(convertNumberedPinyinToToneMarks("B12", false), std::string("B12"));
        EXPECT_EQ(convertNumberedPinyinToToneMarks("iGluSnFR3", false), std::string("iGluSnFR3"));
        EXPECT_EQ(convertInlineBracketedPinyin("[\xE8\xAE\xA1] CL:\xE8\xB6\x9F[tang4],\xE6\xAC\xA1[ci4]"),
                  std::string("[\xE8\xAE\xA1] CL:\xE8\xB6\x9F[t\xC3\xA0ng],\xE6\xAC\xA1[c\xC3\xAC]"));

        // Stub detection & display formatting across languages
        EXPECT_TRUE(isMissingOrStubPhonetic("", "coactive"));
        EXPECT_TRUE(isMissingOrStubPhonetic("-tiv", "coactive"));
        EXPECT_TRUE(!isMissingOrStubPhonetic("\xC9\x99""bl", "-able"));
        EXPECT_TRUE(isMissingOrStubPhonetic("xx5", "\xE3\x80\x85"));
        EXPECT_TRUE(isMissingOrStubPhonetic("N/A", "foo"));

        // Pinyin renders bare with tone marks (NO IPA slashes!)
        EXPECT_EQ(formatPhoneticForDisplay("\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C", "shen2 jing1 wang3 luo4"),
                  std::string("sh\xC3\xA9n j\xC4\xABng w\xC7\x8Eng lu\xC3\xB2"));
        EXPECT_EQ(formatPhoneticForDisplay("\xE7\xA5\x9E\xE7\xBB\x8F", "/sh\xC3\xA9n j\xC4\xABng/"),
                  std::string("sh\xC3\xA9n j\xC4\xABng"));
        EXPECT_EQ(formatPhoneticForDisplay("\xE5\x90\x97", "ma5"), std::string("ma"));

        // English & other languages render in single IPA slashes (normalizing ECDICT quirks)
        EXPECT_EQ(formatPhoneticForDisplay("ephemeral", "i'fem\xD3\x99r\xD3\x99l"),
                  std::string("/i\xCB\x88""fem\xC9\x99r\xC9\x99l/"));
        EXPECT_EQ(formatPhoneticForDisplay("ubiquitous", "/ju:'bikwit\xC9\x99s/"),
                  std::string("/ju\xCB\x90\xCB\x88""bikwit\xC9\x99s/"));
        EXPECT_EQ(formatPhoneticForDisplay("algoritmalar\xC4\xB1", "al\xC9\xA1o\xC9\xBEitma\xCB\x88la\xC9\xBE\xC9\xAF"),
                  std::string("/al\xC9\xA1o\xC9\xBEitma\xCB\x88la\xC9\xBE\xC9\xAF/"));

        // Japanese Kana+IPA & bare Kana do NOT get double-wrapped in slashes
        EXPECT_EQ(formatPhoneticForDisplay("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E", "\xE3\x81\xAB\xE3\x81\xBB\xE3\x82\x93\xE3\x81\x94 /\xC9\xB2iho\xC5\x8B\xC9\xA1o/"),
                  std::string("\xE3\x81\xAB\xE3\x81\xBB\xE3\x82\x93\xE3\x81\x94 /\xC9\xB2iho\xC5\x8B\xC9\xA1o/"));
        EXPECT_EQ(formatPhoneticForDisplay("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E", "\xE3\x81\xAB\xE3\x81\xBB\xE3\x82\x93\xE3\x81\x94"),
                  std::string("\xE3\x81\xAB\xE3\x81\xBB\xE3\x82\x93\xE3\x81\x94"));
    }

    std::wstring trHdict = tmpDir + L"hoverdict_test_tr.hdict";
    std::vector<HdictRawEntry> trEntries = {
        { toLowerUtf8("\xC4\xB0stanbul", true), "\xC4\xB0stanbul", "", "", "", "Istanbul", "Istanbul" },
        { toLowerUtf8("\xC3\xB6\xC4\x9Frenci", true), "\xC3\xB6\xC4\x9Frenci", "", "", "", "student", "student" },
        { toLowerUtf8("\xC3\xA7\xC3\xB6z\xC3\xBCmleme", true), "\xC3\xA7\xC3\xB6z\xC3\xBCmleme", "", "", "", "analysis", "analysis" }
    };
    EXPECT_TRUE(writeHdictFile(trHdict, "TR-TEST", std::move(trEntries), err));
    {
        DictManager dm;
        dm.loadFromPaths({ wideToUtf8(trHdict) });
        EXPECT_TRUE(dm.lookup("\xC4\xB0STANBUL").found);
        EXPECT_TRUE(dm.lookup("\xC3\x96\xC4\x9E" "RENC\xC4\xB0").found);
        EXPECT_TRUE(dm.lookup("\xC3\x87\xC3\xB6z\xC3\xBCmleme").found);
    }

    DeleteFileW(csvPath.c_str());
    DeleteFileW(ecHdict.c_str());
    DeleteFileW(ceHdict.c_str());
    DeleteFileW(trHdict.c_str());

    const auto& cat = getOfficialDictCatalog();
    EXPECT_TRUE(cat.size() >= 35);
    EXPECT_EQ(iso639_3ToShortCode("eng"), std::string("en"));
    EXPECT_EQ(iso639_3ToShortCode("zho"), std::string("zh"));
    EXPECT_EQ(iso639_3ToShortCode("tur"), std::string("tr"));
    EXPECT_EQ(iso639_3ToShortCode("deu"), std::string("de"));
    EXPECT_EQ(targetLanguageNameToShortCode("Simplified Chinese"), std::string("zh"));
    EXPECT_EQ(targetLanguageNameToShortCode("Turkish"), std::string("tr"));

    auto enToTr = filterDictCatalog(cat, "en", "tr");
    EXPECT_TRUE(!enToTr.empty() && enToTr[0].id == "freedict-eng-tur");
    auto enToEn = filterDictCatalog(cat, "en", "en");
    EXPECT_TRUE(enToEn.size() >= 2 && enToEn[0].id == "ecdict-compact");
    EXPECT_TRUE(collectDictCatalogLanguages(cat, true).size() >= 12);
    EXPECT_TRUE(collectDictCatalogLanguages(cat, false).size() >= 12);

    const std::string sampleJson = R"([
        {"name":"eng-tur","headwords":"36589","edition":"0.3","releases":[
            {"platform":"src","size":"123","URL":"https://example/src.tar.xz"},
            {"platform":"stardict","size":"2130360","URL":"https://download.freedict.org/dictionaries/eng-tur/0.3/freedict-eng-tur-0.3.stardict.tar.xz"}
        ]},
        {"name":"jpn-deu","headwords":"109546","edition":"0.2.0","releases":[
            {"platform":"stardict","size":"4587148","URL":"https://download.freedict.org/dictionaries/jpn-deu/0.2.0/freedict-jpn-deu-0.2.0.stardict.tar.xz"}
        ]}
    ])";
    std::vector<OfficialDictSpec> parsed;
    EXPECT_TRUE(parseFreeDictDatabaseJson(sampleJson, parsed));
    EXPECT_EQ(parsed.size(), static_cast<size_t>(2));
    EXPECT_EQ(parsed[0].sourceLang, std::string("en"));
    EXPECT_EQ(parsed[0].targetLang, std::string("tr"));
    EXPECT_EQ(parsed[0].approxHeadwords, static_cast<uint32_t>(36589));
    EXPECT_EQ(parsed[1].sourceLang, std::string("ja"));
    EXPECT_EQ(parsed[1].targetLang, std::string("de"));

    EXPECT_TRUE(localizedModelTierBadge(UiLang::ZhHans, "qwen3.5-9b-q4_k_m", "Recommended") != L"Recommended");
    EXPECT_TRUE(localizedModelSummary(UiLang::ZhHans, "hy-mt3-7b-q4_k_m", "fallback") != L"fallback");
    EXPECT_TRUE(localizedModelTierBadge(UiLang::Tr, "qwen3.5-9b-q4_k_m", "Recommended") != L"Recommended");
    EXPECT_TRUE(localizedDictLanguageName(UiLang::ZhHans, "tr").find(L"\x571F\x8033\x5176") != std::wstring::npos);

    const char* kAllFreeDictCodes[] = {
        "afr", "ara", "ast", "bre", "bul", "cat", "ces", "ckb", "cym", "dan", "deu", "ell",
        "eng", "epo", "est", "fin", "fra", "gla", "gle", "hin", "hrv", "hun", "ind", "isl",
        "ita", "jpn", "kha", "kmr", "kur", "lat", "lit", "mkd", "mlg", "nld", "nno", "nob",
        "nor", "oci", "pol", "por", "rom", "rus", "san", "slk", "slv", "spa", "srp", "swe",
        "swh", "tur", "wol", "zho"
    };
    for (const char* c3 : kAllFreeDictCodes) {
        std::string sc = iso639_3ToShortCode(c3);
        EXPECT_TRUE(localizedDictLanguageName(UiLang::En, sc).size() > 3);
        EXPECT_TRUE(localizedDictLanguageName(UiLang::ZhHans, sc).size() > 3);
        EXPECT_TRUE(localizedDictLanguageName(UiLang::Tr, sc).size() > 3);
    }
}
