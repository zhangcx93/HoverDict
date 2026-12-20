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
#include "dict/system_dict.h"
#include "ui/dict_view_model.h"

#include <miniz.h>
#include <atomic>
#include <chrono>
#include <cstdlib>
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
    EXPECT_TRUE(contains(generateLemmaCandidates("teacher's"), "teacher"));
    // Proclitic elisions (French/Italian/etc.): resolve right stem, never 1-letter left proclitic ("l" / "d")
    const auto frElision = generateLemmaCandidates("L'intelligence");
    EXPECT_TRUE(contains(frElision, "intelligence"));
    EXPECT_TRUE(!contains(frElision, "l"));
    const auto frDe = generateLemmaCandidates("d'aujourd'hui");
    EXPECT_TRUE(!contains(frDe, "d"));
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
            std::ofstream df(fsPathFromWide(dict), std::ios::binary);
            df.write(def.data(), static_cast<std::streamsize>(def.size()));
        }
        {
            std::vector<uint8_t> ib;
            const char* w = "ephemeral";
            ib.insert(ib.end(), w, w + std::strlen(w) + 1);
            writeBE32(ib, 0);
            writeBE32(ib, static_cast<uint32_t>(def.size()));
            std::ofstream xf(fsPathFromWide(idx), std::ios::binary);
            xf.write(reinterpret_cast<const char*>(ib.data()), static_cast<std::streamsize>(ib.size()));
        }
        {
            std::ofstream f(fsPathFromWide(ifo));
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
        EXPECT_TRUE(sd.containsExact("ephemeral"));
        EXPECT_TRUE(!sd.containsExact("nonexistent"));
        sd.close();

        removeFileIfExistsW(ifo);
        removeFileIfExistsW(idx);
        removeFileIfExistsW(dict);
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

        std::vector<uint8_t> hdrBytes = utf8ToUtf16LeBytes(
            "<Dictionary GeneratedByEngineVersion=\"2.0\" Encoding=\"UTF-8\" Encrypted=\"0\" Title=\"UnitTestMDX\" />");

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
            std::ofstream mf(fsPathFromWide(mdxPath), std::ios::binary);
            mf.write(reinterpret_cast<const char*>(mdx.data()), static_cast<std::streamsize>(mdx.size()));
        }

        MdxReader mr;
        EXPECT_TRUE(mr.open(mdxPath));
        DictEntry e;
        EXPECT_TRUE(mr.lookupExact("ephemera", e));
        EXPECT_EQ(e.source, std::string("UnitTestMDX"));
        EXPECT_TRUE(!e.senses.empty());
        EXPECT_EQ(e.senses[0].pos, std::string("n."));
        EXPECT_TRUE(mr.containsExact("ephemera"));
        EXPECT_TRUE(mr.containsExact("ephemeral"));
        EXPECT_TRUE(!mr.containsExact("nonexistent"));
        mr.close();

        removeFileIfExistsW(mdxPath);
    }

    // 3) Zero-copy BlockLruCache::getShared identity check
    {
        BlockLruCache<uint32_t, 4> lru;
        lru.put(7u, std::vector<uint8_t>{ 1, 2, 3, 4 });
        auto p1 = lru.getShared(7u);
        auto p2 = lru.getShared(7u);
        EXPECT_TRUE(p1 != nullptr && p2 != nullptr);
        EXPECT_TRUE(p1.get() == p2.get());
        EXPECT_EQ(p1->size(), static_cast<size_t>(4));
    }

    // 4) Unicode case-folding consistency across StarDict, MDict (@LINK), Lemmatizer, and DictManager
    {
        EXPECT_EQ(generateLemmaCandidates("\xC3\x9C" "BUNGEN")[0], std::string("\xC3\xBC" "bungen"));

        // StarDict with capitalized German, French, Cyrillic, and Turkish headwords
        std::wstring ifo = base + L"uni_sd.ifo";
        std::wstring idx = base + L"uni_sd.idx";
        std::wstring dict = base + L"uni_sd.dict";
        struct KwDef { const char* hw; const char* def; };
        const KwDef sdItems[] = {
            { "\xC3\x9C" "bung", "n. exercise; practice" },
            { "\xC3\x89" "cole", "n. school" },
            { "\xD0\x9C\xD0\xBE\xD1\x81\xD0\xBA\xD0\xB2\xD0\xB0", "n. Moscow" },
            { "I\xC5\x9F\xC4\xB1" "k", "n. light" },
            { "\xC4\xB0" "stanbul", "n. Istanbul" }
        };
        std::vector<uint8_t> dictBytes;
        std::vector<uint8_t> idxBytes;
        for (const auto& it : sdItems) {
            uint32_t off = static_cast<uint32_t>(dictBytes.size());
            uint32_t sz = static_cast<uint32_t>(std::strlen(it.def));
            dictBytes.insert(dictBytes.end(), it.def, it.def + sz);
            idxBytes.insert(idxBytes.end(), it.hw, it.hw + std::strlen(it.hw) + 1);
            writeBE32(idxBytes, off);
            writeBE32(idxBytes, sz);
        }
        {
            std::ofstream df(fsPathFromWide(dict), std::ios::binary);
            df.write(reinterpret_cast<const char*>(dictBytes.data()), static_cast<std::streamsize>(dictBytes.size()));
            std::ofstream xf(fsPathFromWide(idx), std::ios::binary);
            xf.write(reinterpret_cast<const char*>(idxBytes.data()), static_cast<std::streamsize>(idxBytes.size()));
            std::ofstream f(fsPathFromWide(ifo));
            f << "StarDict's dict ifo file\nversion=2.4.2\nwordcount=5\nidxfilesize=" << idxBytes.size()
              << "\nbookname=UnicodeSD\nsametypesequence=m\n";
        }

        DictManager dmSd;
        dmSd.loadFromPaths({ wideToUtf8(ifo) });
        for (const char* q : { "\xC3\x9C" "bung", "\xC3\xBC" "bung", "\xC3\x9C" "BUNG",
                               "\xC3\x89" "cole", "\xC3\xA9" "cole", "\xC3\x89" "COLE",
                               "\xD0\x9C\xD0\xBE\xD1\x81\xD0\xBA\xD0\xB2\xD0\xB0",
                               "\xD0\xBC\xD0\xBE\xD1\x81\xD0\xBA\xD0\xB2\xD0\xB0",
                               "\xD0\x9C\xD0\x9E\xD0\xA1\xD0\x9A\xD0\x92\xD0\x90",
                               "I\xC5\x9F\xC4\xB1" "k", "\xC4\xB1\xC5\x9F\xC4\xB1" "k", "I\xC5\x9E" "IK",
                               "\xC4\xB0" "stanbul", "istanbul", "\xC4\xB0" "STANBUL" }) {
            EXPECT_TRUE(dmSd.containsWord(q));
            EXPECT_TRUE(dmSd.lookup(q).found);
        }
        dmSd.loadFromPaths({});
        removeFileIfExistsW(ifo);
        removeFileIfExistsW(idx);
        removeFileIfExistsW(dict);

        // MDict v2.0 with capitalized Unicode headword + @@@LINK= redirect to capitalized Unicode target
        std::wstring mdxUni = base + L"uni.mdx";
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
        std::vector<uint8_t> hdrBytes = utf8ToUtf16LeBytes(
            "<Dictionary GeneratedByEngineVersion=\"2.0\" Encoding=\"UTF-8\" Encrypted=\"0\" Title=\"UniMDX\" />");
        std::string r0 = "<div>n. school</div>";
        std::string r1 = "@@@LINK=\xC3\x89" "cole";
        std::vector<uint8_t> recRaw(r0.begin(), r0.end());
        recRaw.push_back(0);
        uint64_t r1Off = recRaw.size();
        recRaw.insert(recRaw.end(), r1.begin(), r1.end());
        recRaw.push_back(0);
        auto recBlk = zlibBlock(recRaw);

        const std::string w0 = "\xC3\x89" "cole";
        const std::string w1 = "\xC3\x89" "coles";
        std::vector<uint8_t> kbRaw;
        writeBE64(kbRaw, 0);
        kbRaw.insert(kbRaw.end(), w0.begin(), w0.end());
        kbRaw.push_back(0);
        writeBE64(kbRaw, r1Off);
        kbRaw.insert(kbRaw.end(), w1.begin(), w1.end());
        kbRaw.push_back(0);
        auto kbComp = zlibBlock(kbRaw);

        std::vector<uint8_t> kbiRaw;
        writeBE64(kbiRaw, 2);
        writeBE16(kbiRaw, static_cast<uint16_t>(w0.size()));
        kbiRaw.insert(kbiRaw.end(), w0.begin(), w0.end());
        kbiRaw.push_back(0);
        writeBE16(kbiRaw, static_cast<uint16_t>(w1.size()));
        kbiRaw.insert(kbiRaw.end(), w1.begin(), w1.end());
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
        size_t mdxRecPayloadStart = mdx.size();
        mdx.insert(mdx.end(), recBlk.begin(), recBlk.end());
        {
            std::ofstream mf(fsPathFromWide(mdxUni), std::ios::binary);
            mf.write(reinterpret_cast<const char*>(mdx.data()), static_cast<std::streamsize>(mdx.size()));
        }

        DictManager dmMdx;
        dmMdx.loadFromPaths({ wideToUtf8(mdxUni) });
        EXPECT_TRUE(dmMdx.lookup("\xC3\xA9" "cole").found);
        EXPECT_TRUE(dmMdx.lookup("\xC3\x89" "COLE").found);
        DictEntry redir = dmMdx.lookup("\xC3\xA9" "coles");
        EXPECT_TRUE(redir.found);
        EXPECT_TRUE(!redir.senses.empty() && redir.senses[0].zh.find("school") != std::string::npos);
        dmMdx.loadFromPaths({});

        // 5) Corrupt compressed record payload in MDX & HDICT to prove containsExact / containsWord /
        //    hasLocalOfflineEntry perform ZERO block decompression or record reads.
        for (size_t i = mdxRecPayloadStart + 8; i < mdx.size(); ++i) mdx[i] = 0xFFu;
        {
            std::ofstream mf(fsPathFromWide(mdxUni), std::ios::binary | std::ios::trunc);
            mf.write(reinterpret_cast<const char*>(mdx.data()), static_cast<std::streamsize>(mdx.size()));
        }

        std::wstring corruptHdict = base + L"corrupt.hdict";
        std::string hdErr;
        std::vector<HdictRawEntry> hdRaw = {
            { "run", "run", "", "", "", "v. move fast", "" },
            { "\xC3\xBC" "bung", "\xC3\x9C" "bung", "", "DE", "", "n. exercise", "" },
            { "\xC3\xBC" "bungen", "\xC3\x9C" "bungen", "", "", "\xC3\x9C" "bung", "pl. of \xC3\x9C" "bung", "" }
        };
        EXPECT_TRUE(writeHdictFile(corruptHdict, "CorruptTest", std::move(hdRaw), hdErr));
        // Verify Unicode lemma enrichment before corrupting HDICT block bytes
        {
            DictManager dmEnrich;
            dmEnrich.loadFromPaths({ wideToUtf8(corruptHdict) });
            DictEntry plHit = dmEnrich.lookup("\xC3\x9C" "bungen");
            EXPECT_TRUE(plHit.found);
            EXPECT_EQ(plHit.tags, std::string("DE"));
        }
        {
            std::vector<uint8_t> hbytes;
            EXPECT_TRUE(readFileBytesW(corruptHdict, hbytes));
            HdictHeader hdr{};
            std::memcpy(&hdr, hbytes.data(), sizeof(HdictHeader));
            HdictBlockMeta bm{};
            std::memcpy(&bm, hbytes.data() + hdr.blockTableOffset, sizeof(HdictBlockMeta));
            for (size_t i = 0; i < bm.compressedSize; ++i) {
                hbytes[static_cast<size_t>(bm.fileOffset) + i] = 0xFFu;
            }
            std::ofstream hf(fsPathFromWide(corruptHdict), std::ios::binary | std::ios::trunc);
            hf.write(reinterpret_cast<const char*>(hbytes.data()), static_cast<std::streamsize>(hbytes.size()));
        }

        DictManager dmIndexOnly;
        dmIndexOnly.loadFromPaths({ wideToUtf8(corruptHdict), wideToUtf8(mdxUni) });
        // Full lookup must fail because record payloads are intentionally corrupted
        EXPECT_TRUE(!dmIndexOnly.lookup("run").found);
        EXPECT_TRUE(!dmIndexOnly.lookup("\xC3\xA9" "cole").found);
        // Index-only existence probes must succeed in O(log N) without touching record blocks!
        EXPECT_TRUE(dmIndexOnly.hasLocalOfflineEntry("RUN"));
        EXPECT_TRUE(dmIndexOnly.hasLocalOfflineEntry("\xC3\x9C" "BUNG"));
        EXPECT_TRUE(dmIndexOnly.hasLocalOfflineEntry("\xC3\x89" "COLE"));
        EXPECT_TRUE(dmIndexOnly.containsWord("Running"));
        EXPECT_TRUE(dmIndexOnly.containsWord("ru-n"));
        EXPECT_TRUE(dmIndexOnly.containsWord("\xC3\xA9" "coles"));
        EXPECT_TRUE(!dmIndexOnly.containsWord("definitelynotawordxyz"));
        dmIndexOnly.loadFromPaths({});

        removeFileIfExistsW(mdxUni);
        removeFileIfExistsW(corruptHdict);
    }
}

void testRealHdictIfPresent() {
#ifdef HOVERDICT_SOURCE_DIR
    std::string root = HOVERDICT_SOURCE_DIR;
#else
    std::string root = ".";
#endif
    std::string pathUtf8 = root + "/release/dicts/ecdict.hdict";
    if (!fileExistsUtf8(pathUtf8)) {
        pathUtf8 = root + "/build/dicts/ecdict.hdict";
        if (!fileExistsUtf8(pathUtf8)) return;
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

    auto tCjk0 = std::chrono::steady_clock::now();
    size_t cjkHits = 0;
    for (uint32_t cp = 0x4E00; cp <= 0x9FFF; ++cp) {
        std::string ch;
        encodeUtf8Codepoint(cp, ch);
        if (mgr.hasLocalOfflineEntry(ch)) ++cjkHits;
    }
    double cjkScanMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tCjk0).count();
    std::cout << "Real ECDICT 20992-CJK index-only scan: " << cjkScanMs << " ms (hits=" << cjkHits << ")\n";
    EXPECT_TRUE(cjkScanMs < 150.0);
    EXPECT_TRUE(mgr.containsWord("Representations"));
    EXPECT_TRUE(!mgr.containsWord("nonexistent_token_xyz"));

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
        std::ofstream ofs(fsPathFromWide(csvPath), std::ios::binary);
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
        // Multi-dictionary lookup returns ALL matched dictionaries in priority order
        EXPECT_EQ(borrowed.dictBlocks.size(), static_cast<size_t>(2));
        EXPECT_EQ(borrowed.dictBlocks[0].source, std::string("Custom-NoPhon"));
        EXPECT_EQ(borrowed.dictBlocks[1].source, std::string("ECDICT Core"));
    }
    removeFileIfExistsW(legacyCeHdict);
    removeFileIfExistsW(noPhonDict);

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

    removeFileIfExistsW(csvPath);
    removeFileIfExistsW(ecHdict);
    removeFileIfExistsW(ceHdict);
    removeFileIfExistsW(trHdict);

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

    // macOS System Dictionary parser tests (cross-platform pure C++)
    {
        DictEntry e1;
        const std::string oxfordEnZh =
            "ephemeral | BrE \xC9\xAA\xCB\x88""f\xC9\x9B""m(\xC9\x99)r(\xC9\x99)l, AmE \xC9\x99\xCB\x88""f\xC9\x9B""m\xC9\x99""r\xC9\x99""l | "
            "adjective \xE2\x91\xA0 figurative (short-lived) \xE7\x9F\xAD\xE6\x9A\x82\xE7\x9A\x84 du\xC7\x8E""nz\xC3\xA0""n de "
            "\xE2\x80\xB9""pleasures\xE2\x80\xBA\xE2\x91\xA1 Botany \xE7\x9F\xAD\xE7\x94\x9F\xE7\x9A\x84 du\xC7\x8E""nsh\xC4\x93""ng de";
        EXPECT_TRUE(parseMacSystemDictDefinition("ephemeral", oxfordEnZh, "us", e1));
        EXPECT_TRUE(e1.found);
        EXPECT_EQ(e1.headword, std::string("ephemeral"));
        EXPECT_TRUE(e1.lemma.empty());
        EXPECT_EQ(e1.phonetic, std::string("\xC9\x99\xCB\x88""f\xC9\x9B""m\xC9\x99""r\xC9\x99""l"));
        EXPECT_EQ(e1.senses.size(), static_cast<size_t>(1));
        EXPECT_EQ(e1.senses[0].pos, std::string("adj."));
        EXPECT_TRUE(e1.senses[0].zh.find("\xE7\x9F\xAD\xE6\x9A\x82\xE7\x9A\x84") != std::string::npos);
        EXPECT_TRUE(e1.senses[0].zh.find("du\xC7\x8E") == std::string::npos); // trailing Pinyin stripped
        // Full rich sections preserve collocations and every numbered sense untruncated
        EXPECT_EQ(e1.dictBlocks.size(), static_cast<size_t>(1));
        EXPECT_TRUE(!e1.dictBlocks[0].fullSections.empty());
        EXPECT_EQ(e1.dictBlocks[0].fullSections[0].heading, std::string("adj."));
        EXPECT_EQ(e1.dictBlocks[0].fullSections[0].lines.size(), static_cast<size_t>(2));
        EXPECT_TRUE(e1.dictBlocks[0].fullSections[0].lines[0].find("pleasures") != std::string::npos);

        // Full Oxford Dictionary of English: mid-body POS transition + DERIVATIVES + ORIGIN preserved
        DictEntry eFullOde;
        const std::string odeEphemeral =
            "ephemeral | \xC9\xAA\xCB\x88""f\xC9\x9B""m(\xC9\x99)r(\xC9\x99)l | "
            "adjective lasting for a very short time: fashions are ephemeral. "
            "\xE2\x80\xA2 (chiefly of plants) having a very short life cycle: chickweed is ephemeral. "
            "noun an ephemeral plant: ephemerals avoid drought as seeds. "
            "DERIVATIVES ephemerality noun ephemerally adverb "
            "ORIGIN late 16th century: from Greek ephemeros.";
        EXPECT_TRUE(parseMacSystemDictDefinition("ephemeral", odeEphemeral, "us", eFullOde, "Oxford Dictionary of English"));
        EXPECT_EQ(eFullOde.source, std::string("Oxford Dictionary of English"));
        EXPECT_EQ(eFullOde.dictBlocks.size(), static_cast<size_t>(1));
        EXPECT_EQ(eFullOde.dictBlocks[0].fullSections.size(), static_cast<size_t>(4));
        EXPECT_EQ(eFullOde.dictBlocks[0].fullSections[0].heading, std::string("adj."));
        EXPECT_EQ(eFullOde.dictBlocks[0].fullSections[0].lines.size(), static_cast<size_t>(2));
        EXPECT_EQ(eFullOde.dictBlocks[0].fullSections[1].heading, std::string("n."));
        EXPECT_EQ(eFullOde.dictBlocks[0].fullSections[2].heading, std::string("DERIVATIVES"));
        EXPECT_EQ(eFullOde.dictBlocks[0].fullSections[3].heading, std::string("ORIGIN"));

        // Full Oxford EN-ZH idioms + PHRASES splitting in ODE
        DictEntry eIdioms;
        const std::string oxApple =
            "apple | BrE \xCB\x88""apl, AmE \xCB\x88\xC3\xA6""p(\xC9\x99)l | "
            "noun (fruit) \xE8\x8B\xB9\xE6\x9E\x9C p\xC3\xAD""nggu\xC7\x92\xE2\x96\xB8 the apple of sb's eye \xE6\x8E\x8C\xE4\xB8\x8A\xE6\x98\x8E\xE7\x8F\xA0"
            "\xE2\x96\xB8 upset the apple cart \xE6\x89\x93\xE4\xB9\xB1\xE8\xAE\xA1\xE5\x88\x92";
        EXPECT_TRUE(parseMacSystemDictDefinition("apple", oxApple, "us", eIdioms, "Oxford EN-ZH"));
        EXPECT_EQ(eIdioms.dictBlocks[0].fullSections[0].lines.size(), static_cast<size_t>(3));
        EXPECT_TRUE(eIdioms.dictBlocks[0].fullSections[0].lines[1].find("apple of sb's eye") != std::string::npos);
        EXPECT_TRUE(eIdioms.dictBlocks[0].fullSections[0].lines[2].find("upset the apple cart") != std::string::npos);

        DictEntry ePhrases;
        const std::string odeApple =
            "apple | \xCB\x88""apl | noun 1 the round fruit of a tree. 2 the tree bearing apples. "
            "PHRASES the apple of one's eye a cherished person. [origin note]apples and oranges two different things. "
            "upset the apple cart spoil a plan. ORIGIN Old English aeppel.";
        EXPECT_TRUE(parseMacSystemDictDefinition("apple", odeApple, "us", ePhrases, "Oxford Dictionary of English"));
        EXPECT_EQ(ePhrases.dictBlocks[0].fullSections.size(), static_cast<size_t>(3));
        EXPECT_EQ(ePhrases.dictBlocks[0].fullSections[0].lines.size(), static_cast<size_t>(2));
        EXPECT_EQ(ePhrases.dictBlocks[0].fullSections[1].heading, std::string("PHRASES"));
        EXPECT_EQ(ePhrases.dictBlocks[0].fullSections[1].lines.size(), static_cast<size_t>(3));
        EXPECT_EQ(ePhrases.dictBlocks[0].fullSections[2].heading, std::string("ORIGIN"));

        DictEntry e2;
        const std::string oxfordEnEn =
            "Sinicize | \xCB\x88s\xC9\xAA""n\xC9\xAA""s\xCA\x8C\xC9\xAA""z, \xCB\x88s\xCA\x8C\xC9\xAA""n\xC9\xAA""s\xCA\x8C\xC9\xAA""z | "
            "(British English also Sinicise) verb [with object] make Chinese in character or form: generations of Chinese children... "
            "DERIVATIVES Sinicization noun";
        EXPECT_TRUE(parseMacSystemDictDefinition("sinicizing", oxfordEnEn, "us", e2));
        EXPECT_EQ(e2.headword, std::string("sinicizing"));
        EXPECT_EQ(e2.lemma, std::string("Sinicize"));
        EXPECT_EQ(e2.senses.size(), static_cast<size_t>(1));
        EXPECT_EQ(e2.senses[0].pos, std::string("v."));
        EXPECT_EQ(e2.senses[0].zh, std::string("make Chinese in character or form"));
        EXPECT_EQ(e2.enSenses.size(), static_cast<size_t>(1));

        DictEntry e3;
        const std::string oxfordZhEn =
            "\xE7\xBF\xBB\xE8\xAF\x91 f\xC4\x81""ny\xC3\xAC A. verb translate\xE2\x96\xB8 \xE5\x8F\xA3\xE5\xA4\xB4\xE7\xBF\xBB\xE8\xAF\x91 oral interpretation "
            "B. noun translator\xE2\x96\xB8 \xE6\x8B\x85\xE4\xBB\xBB\xE7\xBF\xBB\xE8\xAF\x91 act as interpreter";
        EXPECT_TRUE(parseMacSystemDictDefinition("\xE7\xBF\xBB\xE8\xAF\x91", oxfordZhEn, "us", e3));
        EXPECT_EQ(e3.phonetic, std::string("f\xC4\x81""ny\xC3\xAC"));
        EXPECT_EQ(e3.senses.size(), static_cast<size_t>(2));
        EXPECT_EQ(e3.senses[0].pos, std::string("v."));
        EXPECT_EQ(e3.senses[0].zh, std::string("translate"));
        EXPECT_EQ(e3.senses[1].pos, std::string("n."));
        EXPECT_EQ(e3.senses[1].zh, std::string("translator"));

        DictEntry e4;
        EXPECT_TRUE(parseMacSystemDictDefinition("macos", "macOS\nThe operating system for Mac computers.", "us", e4));
        EXPECT_EQ(e4.headword, std::string("macOS"));
        EXPECT_TRUE(!e4.senses.empty() && e4.senses[0].zh.find("operating system") != std::string::npos);

        // Universal cross-platform DictCardModel tests (inline POS, compact collapse & More/Less expand)
        {
            DictEntry combined = eIdioms;
            combined.dictBlocks.push_back(ePhrases.dictBlocks[0]);
            DictSourceBlock ecBlk;
            ecBlk.source = "ECDICT Core";
            ecBlk.headword = "apple";
            ecBlk.senses.push_back({ "n.", "\xE8\x8B\xB9\xE6\x9E\x9C", "apple" });
            combined.dictBlocks.push_back(std::move(ecBlk));

            auto collapsed = ui::buildDictCardModel(
                combined, "Simplified Chinese", UiLang::ZhHans, {}, ui::DictCollapsePolicy::CompactPopup);
            EXPECT_TRUE(collapsed.hasMultipleDicts);
            EXPECT_EQ(collapsed.blocks.size(), static_cast<size_t>(3));
            // Block 0 (Oxford EN-ZH): collapsed to 1 primary line with inline POS ("n."), hiding 2 idioms behind "更多"
            EXPECT_TRUE(collapsed.blocks[0].canExpand);
            EXPECT_TRUE(!collapsed.blocks[0].expanded);
            EXPECT_EQ(collapsed.blocks[0].lines.size(), static_cast<size_t>(1));
            EXPECT_EQ(collapsed.blocks[0].lines[0].pos, std::string("n."));
            EXPECT_EQ(collapsed.blocks[0].toggleLabel, std::string("\xE6\x9B\xB4\xE5\xA4\x9A"));
            // Block 1 (Oxford Dictionary of English): secondary dict collapses to 1 crisp line so AI fits above the fold
            EXPECT_TRUE(collapsed.blocks[1].canExpand);
            EXPECT_EQ(collapsed.blocks[1].lines.size(), static_cast<size_t>(1));
            EXPECT_EQ(collapsed.blocks[1].lines[0].pos, std::string("n."));
            // Block 2 (ECDICT Core): 1 concise line -> no redundant More button!
            EXPECT_TRUE(!collapsed.blocks[2].canExpand);
            EXPECT_EQ(collapsed.blocks[2].lines.size(), static_cast<size_t>(1));

            // Expand block 0 & block 1 -> reveals ALL idioms, PHRASES, and ORIGIN with "收起" label
            auto expanded = ui::buildDictCardModel(
                combined, "Simplified Chinese", UiLang::ZhHans, { true, true, false }, ui::DictCollapsePolicy::CompactPopup);
            EXPECT_TRUE(expanded.blocks[0].expanded);
            EXPECT_EQ(expanded.blocks[0].toggleLabel, std::string("\xE6\x94\xB6\xE8\xB5\xB7"));
            EXPECT_EQ(expanded.blocks[0].lines.size(), static_cast<size_t>(3));
            EXPECT_EQ(expanded.blocks[0].lines[1].kind, ui::DictLineKind::Example);
            EXPECT_TRUE(expanded.blocks[1].expanded);
            EXPECT_TRUE(expanded.blocks[1].lines.size() >= 6);
            bool sawPhrasesHeading = false;
            for (const auto& ln : expanded.blocks[1].lines) {
                if (ln.kind == ui::DictLineKind::AppendixHeading && ln.text == "PHRASES") sawPhrasesHeading = true;
            }
            EXPECT_TRUE(sawPhrasesHeading);
        }

#ifdef __APPLE__
        EXPECT_TRUE(isSystemDictAvailable());
        DictManager dmSys;
        dmSys.loadFromPaths({}, /*includeSystemDict=*/true, "us");
        EXPECT_TRUE(dmSys.hasSystemDictionary());
        DictEntry liveHit = dmSys.lookup("ephemeral");
        if (liveHit.found) {
            EXPECT_TRUE(!liveHit.senses.empty());
            EXPECT_TRUE(!liveHit.dictBlocks.empty());
            EXPECT_TRUE(!liveHit.dictBlocks[0].fullSections.empty());
            // Cached repeat lookup and containsWord must match identically
            DictEntry cachedHit = dmSys.lookup("ephemeral");
            EXPECT_TRUE(cachedHit.found && cachedHit.dictBlocks.size() == liveHit.dictBlocks.size());
            EXPECT_TRUE(dmSys.containsWord("ephemeral"));
            auto activeNames = listActiveSystemDictionaryNames();
            if (activeNames.size() >= 2) {
                DictEntry multiLive = dmSys.lookup("apple");
                EXPECT_TRUE(multiLive.found);
                EXPECT_TRUE(multiLive.dictBlocks.size() >= 2);
            }
            // Verify CJK lookup still succeeds when a Chinese OS dictionary is active
            bool hasZhDict = false;
            for (const auto& n : activeNames) {
                if (n.find("\xE6\xB1\x89") != std::string::npos || n.find("\xE4\xB8\xAD") != std::string::npos) {
                    hasZhDict = true;
                    break;
                }
            }
            if (hasZhDict) {
                DictEntry zhHit = dmSys.lookup("\xE4\xB8\xAD\xE5\x9B\xBD");
                EXPECT_TRUE(zhHit.found && !zhHit.dictBlocks.empty());
                EXPECT_TRUE(dmSys.containsWord("\xE4\xB8\xAD\xE5\x9B\xBD"));
            }
        } else if (std::getenv("CI") == nullptr) {
            EXPECT_TRUE(liveHit.found);
        } else {
            std::cout << "[INFO] Skipping live macOS System Dictionary lookup on headless CI runner (dictionary assets not pre-downloaded).\n";
        }
#endif
    }
}
