#include "test_harness.h"

#include "common/config.h"
#include "common/utf8.h"
#include "dict/dict_downloader.h"
#include "dict/dict_html_parser.h"
#include "dict/dict_manager.h"
#include "dict/hdict_reader.h"
#include "dict/lemmatizer.h"
#include "dict/mdx_reader.h"
#include "dict/phonetic_utils.h"
#include "dict/stardict_reader.h"
#include "dict/system_dict.h"

#include <miniz.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace hoverdict;

namespace {

void writeBE16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    b.push_back(static_cast<uint8_t>(v & 0xFF));
}
void writeBE32(std::vector<uint8_t>& b, uint32_t v) {
    writeBE16(b, static_cast<uint16_t>((v >> 16) & 0xFFFFu));
    writeBE16(b, static_cast<uint16_t>(v & 0xFFFFu));
}
void writeBE64(std::vector<uint8_t>& b, uint64_t v) {
    writeBE32(b, static_cast<uint32_t>(v >> 32));
    writeBE32(b, static_cast<uint32_t>(v & 0xFFFFFFFFu));
}

struct TestKwDef { std::string headword; std::string definition; };

void writeTestStarDict(
    const std::wstring& baseNoExt, const std::string& bookName, const std::vector<TestKwDef>& items) {
    std::vector<uint8_t> dictBytes;
    std::vector<uint8_t> idxBytes;
    for (const auto& it : items) {
        const uint32_t off = static_cast<uint32_t>(dictBytes.size());
        const uint32_t sz = static_cast<uint32_t>(it.definition.size());
        dictBytes.insert(dictBytes.end(), it.definition.begin(), it.definition.end());
        idxBytes.insert(idxBytes.end(), it.headword.begin(), it.headword.end());
        idxBytes.push_back(0);
        writeBE32(idxBytes, off);
        writeBE32(idxBytes, sz);
    }
    {
        std::ofstream df(fsPathFromWide(baseNoExt + L".dict"), std::ios::binary | std::ios::trunc);
        df.write(reinterpret_cast<const char*>(dictBytes.data()), static_cast<std::streamsize>(dictBytes.size()));
    }
    {
        std::ofstream xf(fsPathFromWide(baseNoExt + L".idx"), std::ios::binary | std::ios::trunc);
        xf.write(reinterpret_cast<const char*>(idxBytes.data()), static_cast<std::streamsize>(idxBytes.size()));
    }
    {
        std::ofstream f(fsPathFromWide(baseNoExt + L".ifo"), std::ios::binary | std::ios::trunc);
        f << "StarDict's dict ifo file\nversion=2.4.2\nwordcount=" << items.size()
          << "\nidxfilesize=" << idxBytes.size()
          << "\nbookname=" << bookName << "\nsametypesequence=m\n";
    }
}

void removeTestStarDict(const std::wstring& baseNoExt) {
    removeFileIfExistsW(baseNoExt + L".ifo");
    removeFileIfExistsW(baseNoExt + L".idx");
    removeFileIfExistsW(baseNoExt + L".dict");
}

void writeTestMdxV2(
    const std::wstring& mdxPath, const std::string& title,
    const std::vector<TestKwDef>& items, size_t* outRecPayloadStart = nullptr) {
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

    const std::vector<uint8_t> hdrBytes = utf8ToUtf16LeBytes(
        "<Dictionary GeneratedByEngineVersion=\"2.0\" Encoding=\"UTF-8\" Encrypted=\"0\" Title=\"" + title + "\" />");

    std::vector<uint8_t> recRaw;
    std::vector<uint8_t> kbRaw;
    for (const auto& it : items) {
        const uint64_t recOff = recRaw.size();
        recRaw.insert(recRaw.end(), it.definition.begin(), it.definition.end());
        recRaw.push_back(0);
        writeBE64(kbRaw, recOff);
        kbRaw.insert(kbRaw.end(), it.headword.begin(), it.headword.end());
        kbRaw.push_back(0);
    }
    const auto recBlk = zlibBlock(recRaw);
    const auto kbComp = zlibBlock(kbRaw);

    const std::string& firstHw = items.front().headword;
    const std::string& lastHw = items.back().headword;
    std::vector<uint8_t> kbiRaw;
    writeBE64(kbiRaw, items.size());
    writeBE16(kbiRaw, static_cast<uint16_t>(firstHw.size()));
    kbiRaw.insert(kbiRaw.end(), firstHw.begin(), firstHw.end());
    kbiRaw.push_back(0);
    writeBE16(kbiRaw, static_cast<uint16_t>(lastHw.size()));
    kbiRaw.insert(kbiRaw.end(), lastHw.begin(), lastHw.end());
    kbiRaw.push_back(0);
    writeBE64(kbiRaw, kbComp.size());
    writeBE64(kbiRaw, kbRaw.size());
    const auto kbiComp = zlibBlock(kbiRaw);

    std::vector<uint8_t> mdx;
    writeBE32(mdx, static_cast<uint32_t>(hdrBytes.size()));
    mdx.insert(mdx.end(), hdrBytes.begin(), hdrBytes.end());
    writeBE32(mdx, 0);

    writeBE64(mdx, 1); writeBE64(mdx, items.size()); writeBE64(mdx, kbiRaw.size());
    writeBE64(mdx, kbiComp.size()); writeBE64(mdx, kbComp.size()); writeBE32(mdx, 0);
    mdx.insert(mdx.end(), kbiComp.begin(), kbiComp.end());
    mdx.insert(mdx.end(), kbComp.begin(), kbComp.end());

    writeBE64(mdx, 1); writeBE64(mdx, items.size()); writeBE64(mdx, 16);
    writeBE64(mdx, recBlk.size()); writeBE64(mdx, recBlk.size()); writeBE64(mdx, recRaw.size());
    if (outRecPayloadStart) *outRecPayloadStart = mdx.size();
    mdx.insert(mdx.end(), recBlk.begin(), recBlk.end());

    std::ofstream mf(fsPathFromWide(mdxPath), std::ios::binary | std::ios::trunc);
    mf.write(reinterpret_cast<const char*>(mdx.data()), static_cast<std::streamsize>(mdx.size()));
}

} // namespace

void testLemmatizer() {
    auto contains = [](const std::vector<std::string>& v, const std::string& target) {
        for (const auto& s : v) {
            if (s == target) return true;
        }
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
    EXPECT_EQ(generateLemmaCandidates("\xC3\x9C" "BUNGEN")[0], std::string("\xC3\xBC" "bungen"));

    // Romance proclitic elisions: resolve right stem, never 1-letter left proclitic ("l" / "d")
    const auto frElision = generateLemmaCandidates("L'intelligence");
    EXPECT_TRUE(contains(frElision, "intelligence"));
    EXPECT_FALSE(contains(frElision, "l"));
    const auto frDe = generateLemmaCandidates("d'aujourd'hui");
    EXPECT_FALSE(contains(frDe, "d"));
}

void testStarDictMdxAndIndexOnlyProbes() {
    const std::wstring base = tempTestDirW() + L"hoverdict_dict_";

    // 1. StarDict round-trip + Unicode case-folding (ASCII, German, French, Cyrillic, Turkish)
    const std::wstring sdBase = base + L"uni_sd";
    writeTestStarDict(sdBase, "UnicodeSD", {
        { "ephemeral", "adj. fleeting; short-lived" },
        { "\xC3\x9C" "bung", "n. exercise; practice" },
        { "\xC3\x89" "cole", "n. school" },
        { "\xD0\x9C\xD0\xBE\xD1\x81\xD0\xBA\xD0\xB2\xD0\xB0", "n. Moscow" },
        { "I\xC5\x9F\xC4\xB1" "k", "n. light" },
        { "\xC4\xB0" "stanbul", "n. Istanbul" }
    });

    {
        StarDictReader sd;
        EXPECT_TRUE(sd.open(sdBase + L".ifo"));
        DictEntry e;
        EXPECT_TRUE(sd.lookupExact("ephemeral", e));
        EXPECT_EQ(e.source, std::string("UnicodeSD"));
        EXPECT_TRUE(!e.senses.empty() && e.senses[0].pos == "adj.");
        EXPECT_TRUE(sd.containsExact("ephemeral"));
        EXPECT_FALSE(sd.containsExact("nonexistent"));
    }
    {
        DictManager dmSd;
        dmSd.loadFromPaths({ wideToUtf8(sdBase + L".ifo") });
        const char* kQueries[] = {
            "ephemeral", "EPHEMERAL", "\xC3\x9C" "bung", "\xC3\xBC" "bung", "\xC3\x9C" "BUNG",
            "\xC3\x89" "cole", "\xC3\xA9" "cole", "\xC3\x89" "COLE",
            "\xD0\x9C\xD0\xBE\xD1\x81\xD0\xBA\xD0\xB2\xD0\xB0", "\xD0\xBC\xD0\xBE\xD1\x81\xD0\xBA\xD0\xB2\xD0\xB0",
            "\xD0\x9C\xD0\x9E\xD0\xA1\xD0\x9A\xD0\x92\xD0\x90",
            "I\xC5\x9F\xC4\xB1" "k", "\xC4\xB1\xC5\x9F\xC4\xB1" "k", "I\xC5\x9E" "IK",
            "\xC4\xB0" "stanbul", "istanbul", "\xC4\xB0" "STANBUL"
        };
        for (const char* q : kQueries) {
            EXPECT_TRUE(dmSd.containsWord(q));
            EXPECT_TRUE(dmSd.lookup(q).found);
        }
    }
    removeTestStarDict(sdBase);

    // 2. MDict v2.0 (.mdx) zlib round-trip + ASCII & Unicode @@@LINK= redirects
    const std::wstring mdxPath = base + L"uni.mdx";
    size_t mdxRecPayloadStart = 0;
    writeTestMdxV2(mdxPath, "UniMDX", {
        { "ephemera", "@@@LINK=ephemeral" },
        { "ephemeral", "<div>n. fleeting beauty</div>" },
        { "\xC3\x89" "cole", "<div>n. school</div>" },
        { "\xC3\x89" "coles", "@@@LINK=\xC3\x89" "cole" }
    }, &mdxRecPayloadStart);

    {
        MdxReader mr;
        EXPECT_TRUE(mr.open(mdxPath));
        DictEntry e;
        EXPECT_TRUE(mr.lookupExact("ephemera", e));
        EXPECT_EQ(e.source, std::string("UniMDX"));
        EXPECT_TRUE(!e.senses.empty() && e.senses[0].pos == "n.");
        EXPECT_TRUE(mr.containsExact("ephemera") && mr.containsExact("ephemeral"));
        EXPECT_FALSE(mr.containsExact("nonexistent"));
    }
    {
        DictManager dmMdx;
        dmMdx.loadFromPaths({ wideToUtf8(mdxPath) });
        EXPECT_TRUE(dmMdx.lookup("\xC3\xA9" "cole").found);
        EXPECT_TRUE(dmMdx.lookup("\xC3\x89" "COLE").found);
        const DictEntry redir = dmMdx.lookup("\xC3\xA9" "coles");
        EXPECT_TRUE(redir.found && !redir.senses.empty());
        EXPECT_TRUE(redir.senses[0].zh.find("school") != std::string::npos);
    }

    // 3. Lemma enrichment + 0xFF-corrupted MDX/HDICT payload proof of O(log N) index-only probes
    const std::wstring corruptHdict = base + L"corrupt.hdict";
    std::string hdErr;
    EXPECT_TRUE(writeHdictFile(corruptHdict, "CorruptTest", {
        { "run", "run", "", "", "", "v. move fast", "" },
        { "\xC3\xBC" "bung", "\xC3\x9C" "bung", "", "DE", "", "n. exercise", "" },
        { "\xC3\xBC" "bungen", "\xC3\x9C" "bungen", "", "", "\xC3\x9C" "bung", "pl. of \xC3\x9C" "bung", "" }
    }, hdErr));
    {
        DictManager dmEnrich;
        dmEnrich.loadFromPaths({ wideToUtf8(corruptHdict) });
        const DictEntry plHit = dmEnrich.lookup("\xC3\x9C" "bungen");
        EXPECT_TRUE(plHit.found);
        EXPECT_EQ(plHit.tags, std::string("DE"));
    }

    // Corrupt compressed record blocks in both MDX and HDICT
    {
        std::vector<uint8_t> mbytes;
        EXPECT_TRUE(readFileBytesW(mdxPath, mbytes));
        for (size_t i = mdxRecPayloadStart + 8; i < mbytes.size(); ++i) mbytes[i] = 0xFFu;
        std::ofstream mf(fsPathFromWide(mdxPath), std::ios::binary | std::ios::trunc);
        mf.write(reinterpret_cast<const char*>(mbytes.data()), static_cast<std::streamsize>(mbytes.size()));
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

    {
        DictManager dmIndexOnly;
        dmIndexOnly.loadFromPaths({ wideToUtf8(corruptHdict), wideToUtf8(mdxPath) });
        EXPECT_FALSE(dmIndexOnly.lookup("run").found);
        EXPECT_FALSE(dmIndexOnly.lookup("\xC3\xA9" "cole").found);
        EXPECT_TRUE(dmIndexOnly.hasLocalOfflineEntry("RUN"));
        EXPECT_TRUE(dmIndexOnly.hasLocalOfflineEntry("\xC3\x9C" "BUNG"));
        EXPECT_TRUE(dmIndexOnly.hasLocalOfflineEntry("\xC3\x89" "COLE"));
        EXPECT_TRUE(dmIndexOnly.containsWord("Running"));
        EXPECT_TRUE(dmIndexOnly.containsWord("ru-n"));
        EXPECT_TRUE(dmIndexOnly.containsWord("\xC3\xA9" "coles"));
        EXPECT_FALSE(dmIndexOnly.containsWord("definitelynotawordxyz"));
    }

    removeFileIfExistsW(mdxPath);
    removeFileIfExistsW(corruptHdict);
}

void testRichHtmlXdxfMdxAndFirstMatchMode() {
    // 1. HTML entity decoding (named + decimal + hex &#x27;)
    EXPECT_EQ(decodeHtmlEntitiesUtf8("Let&#x27;s &ldquo;go&rdquo; &mdash; 100&#37; &amp; ok"),
              std::string("Let's \xE2\x80\x9Cgo\xE2\x80\x9D \xE2\x80\x94 100% & ok"));

    const std::wstring base = tempTestDirW() + L"hoverdict_rich_mdx_";
    const std::wstring mdx1 = base + L"primary.mdx";
    const std::wstring mdx2 = base + L"backup.mdx";

    const std::string styleHdr = "<style>.od-tc,.od-ec,.od .zt{display:none}</style>";
    const std::string goHtml = styleHdr +
        "<div class=\"od\"><section class=\"od-sec\" data-layer=\"core\">"
        "<div class=\"od-hd\"><h2 class=\"od-hw\">go</h2></div>"
        "<div class=\"od-meta\"><span class=\"od-b\">A1</span><span class=\"od-b\">\xE5\x9B\x9B\xE7\xBA\xA7</span></div>"
        "<div class=\"od-ipa\"><span class=\"od-ac\">UK</span><span class=\"od-ph\">/\xC9\xA1\xC9\x99\xCA\x8A/</span>"
        "<span class=\"od-ac\">US</span><span class=\"od-ph\">/\xC9\xA1o\xCA\x8A/</span></div>"
        "<div class=\"od-pg\"><div class=\"od-phdr\"><span class=\"od-pos\">verb</span></div><ol class=\"od-sl\">"
        "<li class=\"od-s\"><div class=\"od-sb\">"
        "<div class=\"od-zh\"><span class=\"od-gram\">[vi.]</span><span class=\"od-zht\">"
        "<span class=\"zs\">\xE5\x8E\xBB\xEF\xBC\x9B\xE8\xB5\xB0</span><span class=\"zt\">\xE5\x8E\xBB\xEF\xBC\x9B\xE8\xB5\xB0_TRAD</span></span></div>"
        "<div class=\"od-en\">to move or travel from one place to another</div>"
        "<div class=\"od-exs\"><div class=\"od-ex\"><div class=\"od-exe\">Let&#x27;s go home.</div>"
        "<div class=\"od-exz\"><span class=\"zs\">\xE6\x88\x91\xE4\xBB\xAC\xE5\x9B\x9E\xE5\xAE\xB6\xE5\x90\xA7\xE3\x80\x82</span>"
        "<span class=\"zt\">TRAD_EX</span></div></div></div></div></li></ol></div>"
        "<details class=\"od-fold\"><summary>\xE7\x9B\xB8\xE5\x85\xB3\xE8\xAF\x8D\xE7\xBB\x84</summary>"
        "<ul><li><span class=\"od-fw\">go ahead</span><span class=\"od-fz\">\xE7\xBB\xA7\xE7\xBB\xAD</span></li></ul></details>"
        "</section></div>";

    const std::string mondayHtml = styleHdr +
        "<div class=\"od\"><section class=\"od-sec\"><div class=\"od-hd\"><h2 class=\"od-hw\">Monday</h2></div>"
        "<div class=\"od-pg\"><div class=\"od-phdr\"><span class=\"od-pos\">n.</span></div>"
        "<ol class=\"od-sl\"><li class=\"od-s\"><div class=\"od-sb\"><div class=\"od-zh\">"
        "<span class=\"zs\">\xE6\x98\x9F\xE6\x9C\x9F\xE4\xB8\x80</span><span class=\"zt\">TRAD_MON</span></div></div></li></ol></div>"
        "</section></div>";

    const std::string wentHtml = styleHdr +
        "<div class=\"od\"><section class=\"od-sec\"><div class=\"od-hd\"><h2 class=\"od-hw\">went</h2></div>"
        "<ul class=\"od-infl\"><li data-layer=\"inflection\"><a class=\"od-iw\" href=\"entry://go\">go</a>"
        "<span class=\"od-it\">\xE8\xBF\x87\xE5\x8E\xBB\xE5\xBC\x8F</span></li></ul></section></div>";

    // Sorted ASCII order for MDict v2 key block: go, monday, went
    writeTestMdxV2(mdx1, "Open Learner Dict", {
        { "go", goHtml },
        { "monday", mondayHtml },
        { "went", wentHtml }
    });

    // Backup XDXF/HTML MDX dictionary with "backup_only" and overlapping "go"
    writeTestMdxV2(mdx2, "Backup XDXF Dict", {
        { "backup_only", "<ar><k>backup_only</k><tr>/b\xC3\xA6k/</tr><pos>noun</pos><div>fallback sense</div><ex>sample usage</ex></ar>" },
        { "go", "<div>v. backup travel gloss</div>" }
    });

    {
        MdxReader mrUs, mrUk;
        EXPECT_TRUE(mrUs.open(mdx1, "us") && mrUk.open(mdx1, "uk"));
        DictEntry eUs, eUk;
        EXPECT_TRUE(mrUs.lookupExact("go", eUs) && mrUk.lookupExact("go", eUk));
        EXPECT_TRUE(eUs.phonetic.find("o\xCA\x8A") != std::string::npos);
        EXPECT_TRUE(eUk.phonetic.find("\xC9\x99\xCA\x8A") != std::string::npos);
        EXPECT_TRUE(eUs.tags.find("A1") != std::string::npos && eUs.tags.find("CET4") != std::string::npos);
        EXPECT_TRUE(!eUs.dictBlocks.empty() && eUs.dictBlocks[0].fullSections.size() == 2);
        EXPECT_FALSE(eUs.dictBlocks[0].fullSections[0].isAppendix);
        EXPECT_TRUE(eUs.dictBlocks[0].fullSections[1].isAppendix);
        // Inline <style> display:none hid .zt traditional duplicates and decoded &#x27;
        for (const auto& ln : eUs.dictBlocks[0].fullSections[0].lines) {
            EXPECT_TRUE(ln.find("TRAD") == std::string::npos);
        }
        EXPECT_TRUE(eUs.dictBlocks[0].fullSections[0].lines[1].find("Let's go home.") != std::string::npos);

        DictEntry eMon;
        EXPECT_TRUE(mrUs.lookupExact("monday", eMon));
        EXPECT_EQ(eMon.headword, std::string("Monday"));

        // Single-lemma HTML inflection card resolves base word definitions + IPA while preserving headword & lemma
        DictEntry eWent;
        EXPECT_TRUE(mrUs.lookupExact("went", eWent));
        EXPECT_EQ(eWent.headword, std::string("went"));
        EXPECT_EQ(eWent.lemma, std::string("go"));
        EXPECT_TRUE(!eWent.phonetic.empty() && !eWent.dictBlocks.empty());
        EXPECT_TRUE(eWent.dictBlocks[0].fullSections[0].lines[0].find("\xE5\x8E\xBB") != std::string::npos);
    }

    // 2. Multi-dictionary match mode: "all" (Show All) vs "first" (First Match + backup fallback)
    {
        DictManager dm;
        dm.loadFromPaths({ wideToUtf8(mdx1), wideToUtf8(mdx2) }, false, "us", /*firstMatchOnly=*/false);
        const DictEntry allGo = dm.lookup("go");
        EXPECT_TRUE(allGo.found && allGo.dictBlocks.size() == 2);

        dm.setFirstMatchOnly(true);
        const DictEntry firstGo = dm.lookup("go");
        EXPECT_TRUE(firstGo.found && firstGo.dictBlocks.size() == 1);
        EXPECT_EQ(firstGo.dictBlocks[0].source, std::string("Open Learner Dict"));

        // When primary dictionary misses, "first" mode seamlessly falls back to backup dictionary!
        const DictEntry fbOnly = dm.lookup("backup_only");
        EXPECT_TRUE(fbOnly.found && fbOnly.dictBlocks.size() == 1);
        EXPECT_EQ(fbOnly.dictBlocks[0].source, std::string("Backup XDXF Dict"));
        EXPECT_EQ(fbOnly.dictBlocks[0].fullSections[0].heading, std::string("n."));
    }

    // 3. AppConfig serialization round-trip for dict_match_mode ("first" / "all")
    {
        const std::wstring cfgPath = base + L"cfg.json";
        AppConfig saved;
        saved.dictMatchMode = "first";
        EXPECT_TRUE(saveConfig(cfgPath, saved));
        AppConfig loaded;
        EXPECT_TRUE(loadConfig(cfgPath, loaded));
        EXPECT_EQ(loaded.dictMatchMode, std::string("first"));
        removeFileIfExistsW(cfgPath);
    }

    removeFileIfExistsW(mdx1);
    removeFileIfExistsW(mdx2);
}

void testDictManagerConcurrentReload() {
    // 1. Self-contained synthetic .hdict 4-thread concurrent lookup + hot loadFromPaths reload invariant
    const std::wstring synthPath = tempTestDirW() + L"hoverdict_concurrent_synth.hdict";
    std::vector<HdictRawEntry> synthEntries = {
        { "ephemeral",      "ephemeral",      "ɪˈfemərəl", "GRE",  "", "adj. 短暂的", "adj. short-lived" },
        { "ubiquitous",     "ubiquitous",     "juːˈbɪkwɪtəs", "GRE", "", "adj. 无处不在的", "adj. everywhere" },
        { "run",            "run",            "rʌn",       "CET4", "", "v. 跑；运行", "v. move fast" },
        { "child",          "child",          "tʃaɪld",    "CET4", "", "n. 孩子", "n. young human" },
        { "go",             "go",             "ɡoʊ",       "CET4", "", "v. 去；走\nv. 进行", "v. move; proceed" },
        { "pragmatic",      "pragmatic",      "præɡˈmætɪk","GRE",  "", "adj. 务实的", "adj. practical" },
        { "resilient",      "resilient",      "rɪˈzɪliənt","TOEFL","", "adj. 有韧性的", "adj. adaptable" },
        { "representation", "representation", "ˌreprɪzenˈteɪʃn", "CET6", "", "n. 表示；代表", "n. depiction" }
    };
    for (int i = 0; i < 48; ++i) {
        const std::string w = "synthetic_word_" + std::to_string(i);
        synthEntries.push_back({ w, w, "", "", "", "n. 合成词条", "n. synthetic entry" });
    }
    std::string err;
    EXPECT_TRUE(writeHdictFile(synthPath, "SynthConcurrent", std::move(synthEntries), err));

    const char* kQueries[] = {
        "ephemeral", "ubiquitous", "running", "children", "went", "pragmatic", "resilient", "representations"
    };
    {
        DictManager mgr;
        const std::string synthUtf8 = wideToUtf8(synthPath);
        mgr.loadFromPaths({ synthUtf8 });
        EXPECT_EQ(mgr.loadedInfo().size(), static_cast<size_t>(1));

        std::atomic<bool> failed{ false };
        std::vector<std::thread> readers;
        for (int t = 0; t < 4; ++t) {
            readers.emplace_back([&]() {
                for (int i = 0; i < 300; ++i) {
                    const char* q = kQueries[static_cast<size_t>(i) % (sizeof(kQueries) / sizeof(kQueries[0]))];
                    const DictEntry e = mgr.lookup(q);
                    if (!e.found || e.senses.empty() || !mgr.containsWord(q)) {
                        failed.store(true, std::memory_order_release);
                    }
                }
            });
        }
        for (int r = 0; r < 6; ++r) {
            mgr.loadFromPaths({ synthUtf8 });
        }
        for (auto& th : readers) th.join();
        EXPECT_FALSE(failed.load(std::memory_order_acquire));
    }
    removeFileIfExistsW(synthPath);

    // 2. Optional fast 8-word smoke lookup when real ecdict.hdict is present locally
#ifdef HOVERDICT_SOURCE_DIR
    const std::string root = HOVERDICT_SOURCE_DIR;
#else
    const std::string root = ".";
#endif
    std::string realPath = root + "/release/dicts/ecdict.hdict";
    if (!fileExistsUtf8(realPath)) {
        realPath = root + "/build/dicts/ecdict.hdict";
        if (!fileExistsUtf8(realPath)) return;
    }

    DictManager realMgr;
    realMgr.loadFromPaths({ realPath });
    const auto info = realMgr.loadedInfo();
    EXPECT_EQ(info.size(), static_cast<size_t>(1));
    EXPECT_TRUE(info[0].entries > 700000);
    for (const char* w : kQueries) {
        const DictEntry e = realMgr.lookup(w);
        EXPECT_TRUE(e.found && (!e.senses.empty() || !e.rawFallback.empty()));
    }
    EXPECT_TRUE(realMgr.containsWord("Representations"));
    EXPECT_FALSE(realMgr.containsWord("nonexistent_token_xyz"));
    const DictEntry reprE = realMgr.lookup("representations");
    EXPECT_TRUE(reprE.found && reprE.lemma == "representation" && !reprE.tags.empty());
    const DictEntry wentE = realMgr.lookup("went");
    EXPECT_TRUE(wentE.found && wentE.lemma == "go" && wentE.senses.size() >= 2);
}

void testHdictBuildersAndCatalog() {
    // 1. Recommended dictionary ranking by user language pair
    const auto recEnTr = recommendedDictIdsForConfig({ "en" }, "Turkish");
    EXPECT_TRUE(!recEnTr.empty() && recEnTr[0] == "freedict-eng-tur");
    const auto recEnZh = recommendedDictIdsForConfig({ "en" }, "Simplified Chinese");
    EXPECT_TRUE(!recEnZh.empty() && recEnZh[0] == "ecdict-compact");
    const auto recZhEn = recommendedDictIdsForConfig({ "zh" }, "English");
    EXPECT_TRUE(!recZhEn.empty() && recZhEn[0] == "cc-cedict");
    const auto recTrEn = recommendedDictIdsForConfig({ "tr" }, "English");
    EXPECT_TRUE(!recTrEn.empty() && recTrEn[0] == "freedict-tur-eng");

    // 2. ECDICT CSV -> .hdict & CC-CEDICT -> .hdict builders
    const std::wstring tmpDir = tempTestDirW();
    const std::wstring csvPath = tmpDir + L"hoverdict_test_ecdict.csv";
    const std::wstring ecHdict = tmpDir + L"hoverdict_test_ecdict.hdict";
    {
        std::ofstream ofs(fsPathFromWide(csvPath), std::ios::binary | std::ios::trunc);
        ofs << "word,phonetic,definition,translation,pos,collins,oxford,tag,bnc,frq,exchange,detail,audio\n";
        ofs << "resilient,r\xC9\xAA'z\xC9\xAAlj\xC9\x99nt,\"a. recovering readily from adversity\","
               "\"a. \xE6\x9C\x89\xE5\xBC\xB9\xE6\x80\xA7\xE7\x9A\x84\\na. \xE6\x9C\x89\xE9\x9F\xA7\xE6\x80\xA7\xE7\x9A\x84\","
               "a:100,3,1,toefl gre,5000,4000,,,\n";
    }
    std::string err;
    EXPECT_TRUE(buildHdictFromEcdictCsv(csvPath, ecHdict, true, nullptr, err));
    {
        HdictReader r;
        EXPECT_TRUE(r.open(ecHdict));
        DictEntry e;
        EXPECT_TRUE(r.lookupExact("resilient", e) && e.found);
        EXPECT_EQ(e.headword, std::string("resilient"));
        EXPECT_TRUE(!e.senses.empty() && !e.enSenses.empty());
        EXPECT_TRUE(e.enSenses[0].zh.find("recovering") != std::string::npos);
        EXPECT_TRUE(e.tags.find("TOEFL") != std::string::npos);
    }

    const std::wstring ceHdict = tmpDir + L"hoverdict_test_cedict.hdict";
    const std::string cedictSample =
        "# CC-CEDICT sample\n"
        "\xE7\xA5\x9E\xE7\xB6\x93\xE7\xB6\xB2\xE7\xB5\xA1 \xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C [shen2 jing1 wang3 luo4] /neural network/\n"
        "\xE6\x97\x85\xE8\xA1\x8C \xE6\x97\x85\xE8\xA1\x8C [lu:3 xing2] /to travel/CL:\xE8\xB6\x9F[tang4],\xE6\xAC\xA1[ci4]/\n";
    EXPECT_TRUE(buildHdictFromCedictText(cedictSample, ceHdict, nullptr, err));
    {
        DictManager dm;
        dm.loadFromPaths({ wideToUtf8(ceHdict) });
        const DictEntry simp = dm.lookup("\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C");
        EXPECT_TRUE(simp.found);
        EXPECT_EQ(simp.phonetic, std::string("sh\xC3\xA9n j\xC4\xABng w\xC7\x8Eng lu\xC3\xB2"));
        EXPECT_TRUE(!simp.senses.empty() && simp.senses[0].zh.find("neural network") != std::string::npos);
        EXPECT_TRUE(dm.lookup("\xE7\xA5\x9E\xE7\xB6\x93\xE7\xB6\xB2\xE7\xB5\xA1").found);

        const DictEntry travel = dm.lookup("\xE6\x97\x85\xE8\xA1\x8C");
        EXPECT_TRUE(travel.found);
        EXPECT_EQ(travel.phonetic, std::string("l\xC7\x9A x\xC3\xADng"));
        EXPECT_TRUE(travel.senses.size() >= 2 && travel.senses[1].zh.find("[t\xC3\xA0ng]") != std::string::npos);
    }

    // 3. Legacy CC-CEDICT read-time Pinyin normalization, multi-dict phonetic borrowing, & Turkish HDICT
    const std::wstring legacyCeHdict = tmpDir + L"hoverdict_test_legacy_ce.hdict";
    const std::wstring noPhonDict = tmpDir + L"hoverdict_test_nophon.hdict";
    const std::wstring trHdict = tmpDir + L"hoverdict_test_tr.hdict";
    EXPECT_TRUE(writeHdictFile(legacyCeHdict, "CC-CEDICT", {
        { toLowerUtf8("\xE4\xB8\x80\xE4\xB8\x8B\xE5\x84\xBF"), "\xE4\xB8\x80\xE4\xB8\x8B\xE5\x84\xBF",
          "yi1 xia4 r5", "", "", "erhua form of \xE4\xB8\x80\xE4\xB8\x8B[yi1 xia4]", "" },
        { toLowerUtf8("\xE3\x80\x85"), "\xE3\x80\x85", "xx5", "", "", "iteration mark", "" }
    }, err));
    {
        DictManager dmLegacy;
        dmLegacy.loadFromPaths({ wideToUtf8(legacyCeHdict) });
        const DictEntry erhua = dmLegacy.lookup("\xE4\xB8\x80\xE4\xB8\x8B\xE5\x84\xBF");
        EXPECT_TRUE(erhua.found && erhua.phonetic == "y\xC4\xAB xi\xC3\xA0r");
        EXPECT_TRUE(!erhua.senses.empty() && erhua.senses[0].zh.find("[y\xC4\xAB xi\xC3\xA0]") != std::string::npos);
        const DictEntry unk = dmLegacy.lookup("\xE3\x80\x85");
        EXPECT_TRUE(unk.found && unk.phonetic.empty());
    }
    EXPECT_TRUE(writeHdictFile(noPhonDict, "Custom-NoPhon", {
        { "resilient", "resilient", "", "", "", "direncli", "" }
    }, err));
    {
        DictManager dmMulti;
        dmMulti.loadFromPaths({ wideToUtf8(noPhonDict), wideToUtf8(ecHdict) });
        const DictEntry borrowed = dmMulti.lookup("resilient");
        EXPECT_TRUE(borrowed.found && borrowed.source == "Custom-NoPhon" && !borrowed.phonetic.empty());
        EXPECT_EQ(borrowed.dictBlocks.size(), static_cast<size_t>(2));
        EXPECT_EQ(borrowed.dictBlocks[0].source, std::string("Custom-NoPhon"));
        EXPECT_EQ(borrowed.dictBlocks[1].source, std::string("ECDICT Core"));
    }
    EXPECT_TRUE(writeHdictFile(trHdict, "TR-TEST", {
        { toLowerUtf8("\xC4\xB0stanbul", true), "\xC4\xB0stanbul", "", "", "", "Istanbul", "Istanbul" },
        { toLowerUtf8("\xC3\xB6\xC4\x9Frenci", true), "\xC3\xB6\xC4\x9Frenci", "", "", "", "student", "student" },
        { toLowerUtf8("\xC3\xA7\xC3\xB6z\xC3\xBCmleme", true), "\xC3\xA7\xC3\xB6z\xC3\xBCmleme", "", "", "", "analysis", "analysis" }
    }, err));
    {
        DictManager dmTr;
        dmTr.loadFromPaths({ wideToUtf8(trHdict) });
        EXPECT_TRUE(dmTr.lookup("\xC4\xB0STANBUL").found);
        EXPECT_TRUE(dmTr.lookup("\xC3\x96\xC4\x9E" "RENC\xC4\xB0").found);
        EXPECT_TRUE(dmTr.lookup("\xC3\x87\xC3\xB6z\xC3\xBCmleme").found);
    }

    removeFileIfExistsW(csvPath); removeFileIfExistsW(ecHdict); removeFileIfExistsW(ceHdict);
    removeFileIfExistsW(legacyCeHdict); removeFileIfExistsW(noPhonDict); removeFileIfExistsW(trHdict);

    // 4. Official catalog, ISO-639-3 mapping, filtering, & FreeDict JSON parser
    const auto& cat = getOfficialDictCatalog();
    EXPECT_TRUE(cat.size() >= 35);
    EXPECT_EQ(iso639_3ToShortCode("eng"), std::string("en"));
    EXPECT_EQ(iso639_3ToShortCode("zho"), std::string("zh"));
    EXPECT_EQ(iso639_3ToShortCode("tur"), std::string("tr"));
    EXPECT_EQ(iso639_3ToShortCode("deu"), std::string("de"));
    EXPECT_EQ(targetLanguageNameToShortCode("Simplified Chinese"), std::string("zh"));
    EXPECT_EQ(targetLanguageNameToShortCode("Turkish"), std::string("tr"));

    const auto enToTr = filterDictCatalog(cat, "en", "tr");
    EXPECT_TRUE(!enToTr.empty() && enToTr[0].id == "freedict-eng-tur");
    const auto enToEn = filterDictCatalog(cat, "en", "en");
    EXPECT_TRUE(enToEn.size() >= 3 && enToEn[0].id == "ecdict-compact");
    const auto* oldSpec = findOfficialDictById("open-learner-dict");
    EXPECT_TRUE(oldSpec != nullptr && oldSpec->kind == OfficialDictKind::MdxZip);
    EXPECT_TRUE(oldSpec != nullptr && oldSpec->sourceLang == "en" && oldSpec->targetLang == "zh");
    EXPECT_TRUE(recEnZh.size() >= 2 && recEnZh[1] == "open-learner-dict");

    // 5. Pure-C++ streaming ZIP -> .mdx extraction & DictDownloader::findInstalledPath for MdxZip
    {
        const std::wstring srcMdx = tmpDir + L"hoverdict_zip_src.mdx";
        const std::wstring zipFile = tmpDir + L"hoverdict_test_mdx.zip";
        const std::wstring zipDictDir = tmpDir + L"hoverdict_test_dicts_dir";
        std::filesystem::create_directories(fsPathFromWide(zipDictDir));
        const std::wstring outMdx = zipDictDir + L"/open-learner-dict.mdx";
        writeTestMdxV2(srcMdx, "OpenLearnerZipTest", {
            { "apple", "<div>n. round fruit</div>" },
            { "zebra", "<div>n. striped equid</div>" }
        });
        std::vector<uint8_t> rawMdx;
        EXPECT_TRUE(readFileBytesW(srcMdx, rawMdx) && rawMdx.size() > 64);

        // Build a standard 2-entry PKZIP (ignored .css + raw-deflate .mdx)
        auto writeLE16 = [](std::vector<uint8_t>& b, uint16_t v) {
            b.push_back(static_cast<uint8_t>(v & 0xFF));
            b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        };
        auto writeLE32 = [&](std::vector<uint8_t>& b, uint32_t v) {
            writeLE16(b, static_cast<uint16_t>(v & 0xFFFFu));
            writeLE16(b, static_cast<uint16_t>((v >> 16) & 0xFFFFu));
        };
        mz_stream defStrm{};
        EXPECT_EQ(mz_deflateInit2(&defStrm, MZ_DEFAULT_COMPRESSION, MZ_DEFLATED, -MZ_DEFAULT_WINDOW_BITS, 9, MZ_DEFAULT_STRATEGY), MZ_OK);
        std::vector<uint8_t> defMdx(rawMdx.size() + 128);
        defStrm.next_in = rawMdx.data();
        defStrm.avail_in = static_cast<unsigned int>(rawMdx.size());
        defStrm.next_out = defMdx.data();
        defStrm.avail_out = static_cast<unsigned int>(defMdx.size());
        EXPECT_EQ(mz_deflate(&defStrm, MZ_FINISH), MZ_STREAM_END);
        defMdx.resize(defStrm.total_out);
        mz_deflateEnd(&defStrm);

        struct ZipMemEntry { std::string name; uint16_t method; std::vector<uint8_t> comp; uint32_t uncomp; uint32_t lOff; };
        std::vector<ZipMemEntry> zEntries = {
            { "open-learner-dict.css", 0, { '.', 'o', 'd', '{', '}' }, 5u, 0u },
            { "__MACOSX/._open-learner-dict.mdx", 0, { 0, 1, 2 }, 3u, 0u },
            { "open-learner-dict.mdx", 8, defMdx, static_cast<uint32_t>(rawMdx.size()), 0u }
        };
        std::vector<uint8_t> zipBytes;
        for (auto& ze : zEntries) {
            ze.lOff = static_cast<uint32_t>(zipBytes.size());
            writeLE32(zipBytes, 0x04034B50u);
            writeLE16(zipBytes, 20); writeLE16(zipBytes, 0); writeLE16(zipBytes, ze.method);
            writeLE16(zipBytes, 0); writeLE16(zipBytes, 0); writeLE32(zipBytes, 0);
            writeLE32(zipBytes, static_cast<uint32_t>(ze.comp.size()));
            writeLE32(zipBytes, ze.uncomp);
            writeLE16(zipBytes, static_cast<uint16_t>(ze.name.size()));
            writeLE16(zipBytes, 0);
            zipBytes.insert(zipBytes.end(), ze.name.begin(), ze.name.end());
            zipBytes.insert(zipBytes.end(), ze.comp.begin(), ze.comp.end());
        }
        const uint32_t cdOff = static_cast<uint32_t>(zipBytes.size());
        for (const auto& ze : zEntries) {
            writeLE32(zipBytes, 0x02014B50u);
            writeLE16(zipBytes, 20); writeLE16(zipBytes, 20); writeLE16(zipBytes, 0);
            writeLE16(zipBytes, ze.method); writeLE16(zipBytes, 0); writeLE16(zipBytes, 0);
            writeLE32(zipBytes, 0);
            writeLE32(zipBytes, static_cast<uint32_t>(ze.comp.size()));
            writeLE32(zipBytes, ze.uncomp);
            writeLE16(zipBytes, static_cast<uint16_t>(ze.name.size()));
            writeLE16(zipBytes, 0); writeLE16(zipBytes, 0);
            writeLE16(zipBytes, 0); writeLE16(zipBytes, 0); writeLE32(zipBytes, 0);
            writeLE32(zipBytes, ze.lOff);
            zipBytes.insert(zipBytes.end(), ze.name.begin(), ze.name.end());
        }
        const uint32_t cdSize = static_cast<uint32_t>(zipBytes.size()) - cdOff;
        writeLE32(zipBytes, 0x06054B50u);
        writeLE16(zipBytes, 0); writeLE16(zipBytes, 0);
        writeLE16(zipBytes, static_cast<uint16_t>(zEntries.size()));
        writeLE16(zipBytes, static_cast<uint16_t>(zEntries.size()));
        writeLE32(zipBytes, cdSize); writeLE32(zipBytes, cdOff); writeLE16(zipBytes, 0);
        {
            std::ofstream zf(fsPathFromWide(zipFile), std::ios::binary | std::ios::trunc);
            zf.write(reinterpret_cast<const char*>(zipBytes.data()), static_cast<std::streamsize>(zipBytes.size()));
        }

        std::string zErr;
        EXPECT_TRUE(extractFileByExtFromZip(zipFile, ".mdx", outMdx, nullptr, zErr));
        {
            MdxReader extractedReader;
            EXPECT_TRUE(extractedReader.open(outMdx));
            DictEntry appleHit;
            EXPECT_TRUE(extractedReader.lookupExact("apple", appleHit) && appleHit.found);
        }
        DictDownloader dlCheck(zipDictDir);
        if (oldSpec) EXPECT_TRUE(!dlCheck.findInstalledPath(*oldSpec).empty());

        removeFileIfExistsW(srcMdx);
        removeFileIfExistsW(zipFile);
        removeFileIfExistsW(outMdx);
        std::error_code ec;
        std::filesystem::remove_all(fsPathFromWide(zipDictDir), ec);
    }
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
}

void testPhoneticFormattingInvariants() {
    // 1. Numbered Hanyu Pinyin -> Unicode tone-mark conversion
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

    // 2. Non-Pinyin chemical/scientific identifier preservation
    for (const char* token : { "CO2", "H2O", "MP3", "B12", "iGluSnFR3" }) {
        EXPECT_EQ(convertNumberedPinyinToToneMarks(token, false), std::string(token));
    }
    EXPECT_EQ(convertInlineBracketedPinyin("[\xE8\xAE\xA1] CL:\xE8\xB6\x9F[tang4],\xE6\xAC\xA1[ci4]"),
              std::string("[\xE8\xAE\xA1] CL:\xE8\xB6\x9F[t\xC3\xA0ng],\xE6\xAC\xA1[c\xC3\xAC]"));

    // 3. Stub detection & script-aware display formatting
    EXPECT_TRUE(isMissingOrStubPhonetic("", "coactive"));
    EXPECT_TRUE(isMissingOrStubPhonetic("-tiv", "coactive"));
    EXPECT_FALSE(isMissingOrStubPhonetic("\xC9\x99""bl", "-able"));
    EXPECT_TRUE(isMissingOrStubPhonetic("xx5", "\xE3\x80\x85"));
    EXPECT_TRUE(isMissingOrStubPhonetic("N/A", "foo"));

    EXPECT_EQ(formatPhoneticForDisplay("\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C", "shen2 jing1 wang3 luo4"),
              std::string("sh\xC3\xA9n j\xC4\xABng w\xC7\x8Eng lu\xC3\xB2"));
    EXPECT_EQ(formatPhoneticForDisplay("\xE7\xA5\x9E\xE7\xBB\x8F", "/sh\xC3\xA9n j\xC4\xABng/"),
              std::string("sh\xC3\xA9n j\xC4\xABng"));
    EXPECT_EQ(formatPhoneticForDisplay("\xE5\x90\x97", "ma5"), std::string("ma"));

    EXPECT_EQ(formatPhoneticForDisplay("ephemeral", "i'fem\xD3\x99r\xD3\x99l"),
              std::string("/i\xCB\x88""fem\xC9\x99r\xC9\x99l/"));
    EXPECT_EQ(formatPhoneticForDisplay("ubiquitous", "/ju:'bikwit\xC9\x99s/"),
              std::string("/ju\xCB\x90\xCB\x88""bikwit\xC9\x99s/"));
    EXPECT_EQ(formatPhoneticForDisplay("algoritmalar\xC4\xB1", "al\xC9\xA1o\xC9\xBEitma\xCB\x88la\xC9\xBE\xC9\xAF"),
              std::string("/al\xC9\xA1o\xC9\xBEitma\xCB\x88la\xC9\xBE\xC9\xAF/"));

    EXPECT_EQ(formatPhoneticForDisplay("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E", "\xE3\x81\xAB\xE3\x81\xBB\xE3\x82\x93\xE3\x81\x94 /\xC9\xB2iho\xC5\x8B\xC9\xA1o/"),
              std::string("\xE3\x81\xAB\xE3\x81\xBB\xE3\x82\x93\xE3\x81\x94 /\xC9\xB2iho\xC5\x8B\xC9\xA1o/"));
    EXPECT_EQ(formatPhoneticForDisplay("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E", "\xE3\x81\xAB\xE3\x81\xBB\xE3\x82\x93\xE3\x81\x94"),
              std::string("\xE3\x81\xAB\xE3\x81\xBB\xE3\x82\x93\xE3\x81\x94"));
}

void testMacSystemDictParser() {
    DictEntry e1;
    const std::string oxfordEnZh =
        "ephemeral | BrE \xC9\xAA\xCB\x88""f\xC9\x9B""m(\xC9\x99)r(\xC9\x99)l, AmE \xC9\x99\xCB\x88""f\xC9\x9B""m\xC9\x99""r\xC9\x99""l | "
        "adjective \xE2\x91\xA0 figurative (short-lived) \xE7\x9F\xAD\xE6\x9A\x82\xE7\x9A\x84 du\xC7\x8E""nz\xC3\xA0""n de "
        "\xE2\x80\xB9""pleasures\xE2\x80\xBA\xE2\x91\xA1 Botany \xE7\x9F\xAD\xE7\x94\x9F\xE7\x9A\x84 du\xC7\x8E""nsh\xC4\x93""ng de";
    EXPECT_TRUE(parseMacSystemDictDefinition("ephemeral", oxfordEnZh, "us", e1));
    EXPECT_TRUE(e1.found && e1.lemma.empty());
    EXPECT_EQ(e1.headword, std::string("ephemeral"));
    EXPECT_EQ(e1.phonetic, std::string("\xC9\x99\xCB\x88""f\xC9\x9B""m\xC9\x99""r\xC9\x99""l"));
    EXPECT_EQ(e1.senses.size(), static_cast<size_t>(1));
    EXPECT_EQ(e1.senses[0].pos, std::string("adj."));
    EXPECT_TRUE(e1.senses[0].zh.find("\xE7\x9F\xAD\xE6\x9A\x82\xE7\x9A\x84") != std::string::npos);
    EXPECT_TRUE(e1.senses[0].zh.find("du\xC7\x8E") == std::string::npos);
    EXPECT_EQ(e1.dictBlocks.size(), static_cast<size_t>(1));
    EXPECT_TRUE(!e1.dictBlocks[0].fullSections.empty());
    EXPECT_EQ(e1.dictBlocks[0].fullSections[0].heading, std::string("adj."));
    EXPECT_EQ(e1.dictBlocks[0].fullSections[0].lines.size(), static_cast<size_t>(2));
    EXPECT_TRUE(e1.dictBlocks[0].fullSections[0].lines[0].find("pleasures") != std::string::npos);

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
    EXPECT_EQ(eFullOde.dictBlocks[0].fullSections.size(), static_cast<size_t>(4));
    EXPECT_EQ(eFullOde.dictBlocks[0].fullSections[0].heading, std::string("adj."));
    EXPECT_EQ(eFullOde.dictBlocks[0].fullSections[0].lines.size(), static_cast<size_t>(2));
    EXPECT_EQ(eFullOde.dictBlocks[0].fullSections[1].heading, std::string("n."));
    EXPECT_EQ(eFullOde.dictBlocks[0].fullSections[2].heading, std::string("DERIVATIVES"));
    EXPECT_EQ(eFullOde.dictBlocks[0].fullSections[3].heading, std::string("ORIGIN"));

    DictEntry eIdioms, ePhrases;
    const std::string oxApple =
        "apple | BrE \xCB\x88""apl, AmE \xCB\x88\xC3\xA6""p(\xC9\x99)l | "
        "noun (fruit) \xE8\x8B\xB9\xE6\x9E\x9C p\xC3\xAD""nggu\xC7\x92\xE2\x96\xB8 the apple of sb's eye \xE6\x8E\x8C\xE4\xB8\x8A\xE6\x98\x8E\xE7\x8F\xA0"
        "\xE2\x96\xB8 upset the apple cart \xE6\x89\x93\xE4\xB9\xB1\xE8\xAE\xA1\xE5\x88\x92";
    EXPECT_TRUE(parseMacSystemDictDefinition("apple", oxApple, "us", eIdioms, "Oxford EN-ZH"));
    EXPECT_EQ(eIdioms.dictBlocks[0].fullSections[0].lines.size(), static_cast<size_t>(3));
    EXPECT_TRUE(eIdioms.dictBlocks[0].fullSections[0].lines[1].find("apple of sb's eye") != std::string::npos);

    const std::string odeApple =
        "apple | \xCB\x88""apl | noun 1 the round fruit of a tree. 2 the tree bearing apples. "
        "PHRASES the apple of one's eye a cherished person. [origin note]apples and oranges two different things. "
        "upset the apple cart spoil a plan. ORIGIN Old English aeppel.";
    EXPECT_TRUE(parseMacSystemDictDefinition("apple", odeApple, "us", ePhrases, "Oxford Dictionary of English"));
    EXPECT_EQ(ePhrases.dictBlocks[0].fullSections.size(), static_cast<size_t>(3));
    EXPECT_EQ(ePhrases.dictBlocks[0].fullSections[1].heading, std::string("PHRASES"));
    EXPECT_EQ(ePhrases.dictBlocks[0].fullSections[1].lines.size(), static_cast<size_t>(3));

    DictEntry e2, e3, e4;
    const std::string oxfordEnEn =
        "Sinicize | \xCB\x88s\xC9\xAA""n\xC9\xAA""s\xCA\x8C\xC9\xAA""z | "
        "(British English also Sinicise) verb [with object] make Chinese in character or form: generations... "
        "DERIVATIVES Sinicization noun";
    EXPECT_TRUE(parseMacSystemDictDefinition("sinicizing", oxfordEnEn, "us", e2));
    EXPECT_EQ(e2.headword, std::string("sinicizing"));
    EXPECT_EQ(e2.lemma, std::string("Sinicize"));
    EXPECT_EQ(e2.senses[0].pos, std::string("v."));
    EXPECT_EQ(e2.senses[0].zh, std::string("make Chinese in character or form"));

    const std::string oxfordZhEn =
        "\xE7\xBF\xBB\xE8\xAF\x91 f\xC4\x81""ny\xC3\xAC A. verb translate\xE2\x96\xB8 \xE5\x8F\xA3\xE5\xA4\xB4\xE7\xBF\xBB\xE8\xAF\x91 oral interpretation "
        "B. noun translator\xE2\x96\xB8 \xE6\x8B\x85\xE4\xBB\xBB\xE7\xBF\xBB\xE8\xAF\x91 act as interpreter";
    EXPECT_TRUE(parseMacSystemDictDefinition("\xE7\xBF\xBB\xE8\xAF\x91", oxfordZhEn, "us", e3));
    EXPECT_EQ(e3.phonetic, std::string("f\xC4\x81""ny\xC3\xAC"));
    EXPECT_EQ(e3.senses.size(), static_cast<size_t>(2));
    EXPECT_EQ(e3.senses[0].pos, std::string("v."));
    EXPECT_EQ(e3.senses[1].pos, std::string("n."));

    EXPECT_TRUE(parseMacSystemDictDefinition("macos", "macOS\nThe operating system for Mac computers.", "us", e4));
    EXPECT_EQ(e4.headword, std::string("macOS"));
    EXPECT_TRUE(!e4.senses.empty() && e4.senses[0].zh.find("operating system") != std::string::npos);

    // Heteronym pre-pipe & mid-body POS + phonetics ("record A. noun | ... | ... B. transitive verb | ... | ...")
    DictEntry eHetZh, eHetOde, eNoadRec, eNoadApple;
    const std::string oxRecord =
        "record A. noun | BrE \xCB\x88r\xC9\x9Bk\xC9\x94\xCB\x90""d, AmE \xCB\x88r\xC9\x9Bk\xC9\x99rd | "
        "\xE2\x91\xA0 (of facts) \xE8\xAE\xB0\xE5\xBD\x95 j\xC3\xAC""l\xC3\xB9 "
        "\xE2\x91\xA1 Sport \xE6\x9C\x80\xE9\xAB\x98\xE7\xBA\xAA\xE5\xBD\x95 "
        "B. transitive verb | BrE r\xC9\xAA\xCB\x88k\xC9\x94\xCB\x90""d, AmE r\xC9\x99\xCB\x88k\xC9\x94rd | "
        "\xE2\x91\xA0 (keep account of) \xE8\xAE\xB0\xE5\xBD\x95 j\xC3\xAC""l\xC3\xB9 "
        "\xE2\x91\xA1 (on tape, video, CD) \xE5\xBD\x95\xE5\x88\xB6 l\xC3\xB9""zh\xC3\xAC \xE2\x80\xB9music, film\xE2\x80\xBA";
    EXPECT_TRUE(parseMacSystemDictDefinition("record", oxRecord, "us", eHetZh, "Oxford EN-ZH"));
    EXPECT_EQ(eHetZh.headword, std::string("record"));
    EXPECT_TRUE(eHetZh.lemma.empty());
    EXPECT_EQ(eHetZh.dictBlocks[0].fullSections.size(), static_cast<size_t>(2));
    EXPECT_EQ(eHetZh.dictBlocks[0].fullSections[0].heading, std::string("n."));
    EXPECT_EQ(eHetZh.dictBlocks[0].fullSections[0].lines.size(), static_cast<size_t>(2));
    EXPECT_EQ(eHetZh.dictBlocks[0].fullSections[1].heading, std::string("vt."));
    EXPECT_EQ(eHetZh.dictBlocks[0].fullSections[1].lines.size(), static_cast<size_t>(2));
    EXPECT_TRUE(eHetZh.dictBlocks[0].fullSections[1].lines[0].find("/r\xC9\x99\xCB\x88k\xC9\x94rd/") != std::string::npos);

    const std::string odeRecord =
        "record noun | \xCB\x88r\xC9\x9Bk\xC9\x94\xCB\x90""d | 1 a piece of evidence about the past. "
        "2 the best performance of its kind: he held the world record. "
        "verb [with object] | r\xC9\xAA\xCB\x88k\xC9\x94\xCB\x90""d | 1 set down in writing for later reference. "
        "2 convert (sound or a performance) into a permanent form for reproduction.";
    EXPECT_TRUE(parseMacSystemDictDefinition("record", odeRecord, "uk", eHetOde, "Oxford Dictionary of English"));
    EXPECT_EQ(eHetOde.headword, std::string("record"));
    EXPECT_TRUE(eHetOde.lemma.empty());
    EXPECT_EQ(eHetOde.dictBlocks[0].fullSections.size(), static_cast<size_t>(2));
    EXPECT_EQ(eHetOde.dictBlocks[0].fullSections[0].heading, std::string("n."));
    EXPECT_EQ(eHetOde.dictBlocks[0].fullSections[0].lines.size(), static_cast<size_t>(2));
    EXPECT_EQ(eHetOde.dictBlocks[0].fullSections[1].heading, std::string("v."));
    EXPECT_EQ(eHetOde.dictBlocks[0].fullSections[1].lines.size(), static_cast<size_t>(2));

    // NOAD syllable-dot headwords ("apple ap·ple", "record rec·ordnoun") & homograph merging ("bank 1" + "bank 2")
    EXPECT_TRUE(parseMacSystemDictDefinition("apple", "apple ap\xC2\xB7ple | \xCB\x88""ap(\xC9\x99)l | noun 1 the round fruit of a tree.", "us", eNoadApple, "NOAD"));
    EXPECT_EQ(eNoadApple.headword, std::string("apple"));
    EXPECT_TRUE(eNoadApple.lemma.empty());

    EXPECT_TRUE(parseMacSystemDictDefinition("record", "record rec\xC2\xB7ordnoun | \xCB\x88rek\xC9\x99rd | 1 a piece of evidence.", "us", eNoadRec, "NOAD"));
    EXPECT_EQ(eNoadRec.headword, std::string("record"));
    EXPECT_TRUE(eNoadRec.lemma.empty());
    EXPECT_EQ(eNoadRec.dictBlocks[0].fullSections[0].heading, std::string("n."));

    DictEntry b1, b2, goEntry, wentStub;
    EXPECT_TRUE(parseMacSystemDictDefinition("bank", "bank 1 | ba\xC5\x8Bk | noun 1 the land alongside a river. ORIGIN Old Norse.", "us", b1, "ODE"));
    EXPECT_TRUE(parseMacSystemDictDefinition("bank", "bank 2 | ba\xC5\x8Bk | noun 1 a financial establishment that uses money deposited by customers.", "us", b2, "ODE"));
    mergeMacSystemDictHomograph(b1, std::move(b2));
    EXPECT_EQ(b1.dictBlocks[0].fullSections.size(), static_cast<size_t>(3));
    EXPECT_EQ(b1.dictBlocks[0].fullSections[0].heading, std::string("n."));
    EXPECT_EQ(b1.dictBlocks[0].fullSections[1].heading, std::string("n."));
    EXPECT_EQ(b1.dictBlocks[0].fullSections[2].heading, std::string("ORIGIN"));

    EXPECT_TRUE(parseMacSystemDictDefinition("went", "go | AmE \xC9\xA1o\xCA\x8A | intransitive verb \xE2\x91\xA0 (move) \xE5\x8E\xBB q\xC3\xB9", "us", goEntry, "Oxford EN-ZH"));
    EXPECT_TRUE(parseMacSystemDictDefinition("went", "went | AmE w\xC9\x9Bnt | past tense \xE2\x86\x92 go A, B", "us", wentStub, "Oxford EN-ZH"));
    mergeMacSystemDictHomograph(goEntry, std::move(wentStub), /*extraMatchesExactQuery=*/true);
    EXPECT_EQ(goEntry.lemma, std::string("go"));
    EXPECT_EQ(goEntry.phonetic, std::string("w\xC9\x9Bnt"));
    EXPECT_EQ(goEntry.dictBlocks[0].fullSections.size(), static_cast<size_t>(1));

#ifdef __APPLE__
    EXPECT_TRUE(isSystemDictAvailable());
    const auto activeSys = listActiveSystemDictionaries();
    const auto installedSys = listInstalledSystemDictionaries();
    EXPECT_TRUE(installedSys.size() >= activeSys.size());

    if (!activeSys.empty()) {
        AppConfig migCfg;
        migCfg.useSystemDictionary = true;
        migCfg.dictionaries = { "dicts/ecdict.hdict" };
        normalizeSystemDictionariesInConfig(migCfg);
        EXPECT_TRUE(migCfg.useSystemDictionary);
        EXPECT_TRUE(isMacSystemDictItemToken(migCfg.dictionaries.front()));
        EXPECT_EQ(migCfg.dictionaries.back(), std::string("dicts/ecdict.hdict"));

        DictManager dmSingle;
        dmSingle.loadFromPaths({ activeSys[0].token }, /*includeSystemDict=*/false, "us");
        EXPECT_TRUE(dmSingle.hasSystemDictionary());
        EXPECT_EQ(dmSingle.loadedInfo().size(), static_cast<size_t>(1));
        EXPECT_EQ(dmSingle.loadedInfo()[0].path, activeSys[0].token);
    }

    DictManager dmSys;
    dmSys.loadFromPaths({}, /*includeSystemDict=*/true, "us");
    EXPECT_TRUE(dmSys.hasSystemDictionary());
    const DictEntry liveHit = dmSys.lookup("ephemeral");
    if (liveHit.found) {
        EXPECT_TRUE(!liveHit.senses.empty() && !liveHit.dictBlocks.empty());
        EXPECT_TRUE(!liveHit.dictBlocks[0].fullSections.empty());
        const DictEntry cachedHit = dmSys.lookup("ephemeral");
        EXPECT_TRUE(cachedHit.found && cachedHit.dictBlocks.size() == liveHit.dictBlocks.size());
        EXPECT_TRUE(dmSys.containsWord("ephemeral"));
        const DictEntry bankHit = dmSys.lookup("bank");
        EXPECT_TRUE(bankHit.found && !bankHit.dictBlocks.empty());
        const auto activeNames = listActiveSystemDictionaryNames();
        for (const char* probeWord : { "good", "spotlight", "apple" }) {
            size_t matchingActiveBundles = 0;
            for (const auto& sd : activeSys) {
                DictManager dmOne;
                dmOne.loadFromPaths({ sd.token }, /*includeSystemDict=*/false, "us");
                if (dmOne.lookup(probeWord).found) ++matchingActiveBundles;
            }
            if (matchingActiveBundles >= 2) {
                const DictEntry multiLive = dmSys.lookup(probeWord);
                EXPECT_TRUE(multiLive.found && multiLive.dictBlocks.size() >= matchingActiveBundles);
                break;
            }
        }
        bool hasZhDict = false;
        for (const auto& n : activeNames) {
            if (n.find("\xE6\xB1\x89") != std::string::npos || n.find("\xE4\xB8\xAD") != std::string::npos) {
                hasZhDict = true;
                break;
            }
        }
        if (hasZhDict) {
            const DictEntry zhHit = dmSys.lookup("\xE4\xB8\xAD\xE5\x9B\xBD");
            EXPECT_TRUE(zhHit.found && !zhHit.dictBlocks.empty() && dmSys.containsWord("\xE4\xB8\xAD\xE5\x9B\xBD"));
        }
    } else if (std::getenv("CI") == nullptr) {
        EXPECT_TRUE(liveHit.found);
    } else {
        std::cout << "[INFO] Skipping live macOS System Dictionary lookup on headless CI runner.\n";
    }
#endif
}
