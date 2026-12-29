#include "common/i18n.h"
#include "common/utf8.h"

namespace hoverdict {

namespace {

struct ModelL10n {
    const char* id;
    const char* badgeEn;
    const char* badgeZh;
    const char* badgeTr;
    const char* descEn;
    const char* descZh;
    const char* descTr;
};

constexpr ModelL10n kModelL10n[] = {
    { "qwen3.5-9b-q4_k_m", "Recommended", "综合推荐", "Önerilen",
      "Pareto all-in-one champion: fluent multilingual translation + crisp visual OCR in one model.", "帕累托全能首选：单模型兼顾流畅多语翻译与精准视觉取词识别。", "Hepsi bir arada şampiyon: akıcı çok dilli çeviri + keskin görsel OCR tek modelde." },
    { "hy-mt3-7b-q4_k_m", "Best Translator", "最佳翻译", "En İyi Çeviri",
      "SOTA 102-language translator with exact [[highlight]] support; pairs great with Qwen3-VL 4B.", "顶尖 102 语种专用翻译模型，精准支持高亮对齐；推荐搭配 Qwen3-VL 4B。", "102 dilli üst düzey çeviri modeli, tam vurgu desteği; Qwen3-VL 4B ile harika eşleşir." },
    { "qwen3-vl-4b", "Fast Vision", "极速视觉", "Hızlı Görsel",
      "Proven ultra-accurate word/sentence detector; ideal Vision front-end paired with Hy-MT3.", "成熟稳定的超准词句定位视觉模型；分离模式下搭配 Hy-MT3 的理想前端。", "Kanıtlanmış yüksek doğruluklu kelime/cümle algılayıcı; Hy-MT3 ile ideal görsel ön uç." },
    { "hy-mt3-1.8b-q4_k_m", "Ultra-Light MT", "超轻翻译", "Ultra Hafif MT",
      "Beats commercial translation APIs in just 1.3 GB! Effortless low-VRAM Split upgrade.", "仅 1.3 GB 即可媲美商业翻译 API，低显存设备分离模式的超值升级。", "Yalnızca 1.3 GB ile ticari çeviri API'lerini geçer! Düşük VRAM için zahmetsiz ayrık yükseltme." },
    { "qwen3.5-4b-q4_k_m", "Balanced Light", "轻量均衡", "Dengeli Hafif",
      "Next-gen native VLM upgrade over Qwen3-VL 4B with smoother translation at ~4 GB VRAM.", "新一代原生视觉模型，约 4 GB 显存下比 Qwen3-VL 4B 译文更自然流畅。", "~4 GB VRAM ile Qwen3-VL 4B'ye göre daha akıcı çeviri sunan yeni nesil yerel VLM." },
    { "qwen3-14b-q4_k_m", "Deep Context", "深度语境", "Derin Bağlam",
      "Generalist 14B multilingual LLM for idiomatic nuance, slang, and rich contextual notes.", "14B 通用多语大模型，擅长地道表达、俚语与深度语境注解。", "Deyimler, argo ve zengin bağlam notları için 14B çok dilli genel model." },
    { "gemma-4-12b-q4_k_m", "High Quality", "高质全能", "Yüksek Kalite",
      "Tiny 167 MB vision tower with strong UI/handwriting reading and natural phrasing.", "仅 167 MB 轻量视觉编码器，界面/手写体识别强且措辞自然。", "167 MB kompakt görsel kodlayıcı ile güçlü arayüz/el yazısı okuma ve doğal üslup." },
    { "qwen3.5-2b-q4_k_m", "Ultra-Light", "超轻量级", "Ultra Hafif",
      "Smallest native VLM for 4 GB laptops or featherweight Vision detection in Split mode.", "极简原生视觉模型，适合 4 GB 轻薄本或分离模式下的超轻视觉前端。", "4 GB dizüstüler veya ayrık modda hafif görsel algılama için en küçük yerel VLM." },
    { "gemma-4-26b-a4b-q4_k_m", "Flagship MoE", "旗舰 MoE", "Amiral MoE",
      "26B MoE with 4B active params: flagship vision & translation at 4B speed on RTX 3090/4090.", "26B MoE（4B 激活参数）：在 RTX 3090/4090 上以 4B 速度提供旗舰级视觉与翻译。", "4B aktif parametreli 26B MoE: RTX 3090/4090'da 4B hızıyla amiral düzeyinde kalite." },
    { "hy-mt3-30b-a3b-q4_k_m", "Flagship MT", "旗舰专译", "Amiral MT",
      "Flagship 30B MoE dedicated translator (3B active) for near-instant studio-grade fluency.", "旗舰 30B MoE 专用翻译模型（3B 激活），近乎即时的专业级流畅译文。", "30B MoE (3B aktif) amiral gemisi çeviri modeli ile anında stüdyo kalitesi." },
    { "kokoro-82m", "Best English", "英语首选", "En İyi İngilizce",
      "Studio-grade natural US/UK English voice (68ms GPU / 362ms CPU); lazy-loaded on demand & unloaded to 0 MB when idle. Non-English auto-falls back to OS voice.", "高拟真美式/英式英语本地朗读（GPU 68ms / CPU 362ms），按需加载且空闲自动释放至 0 MB；非英语自动回退系统语音。", "Stüdyo kalitesinde ABD/BK İngilizce yerel ses (68ms GPU / 362ms CPU); isteğe bağlı yüklenir ve boştayken 0 MB'a iner." },
    { "lfm3-audio-2b-q4_k_m", "Best Multilingual", "多语旗舰", "En İyi Çok Dilli",
      "High-fidelity 19-language streaming neural voice (EN, ZH, JA, KO, FR, DE, ES, TR, AR & more; ~35ms GPU / ~155ms CPU TTFA); auto-unloads to 0 MB when idle.", "高保真 19 语种流式本地语音（中/英/日/韩/法/德/西/土/阿等，首音延迟 GPU ~35ms / CPU ~155ms），空闲自动释放至 0 MB。", "19 dilli akışlı yerel yapay zeka sesi (EN, ZH, JA, KO, FR, DE, ES, TR, AR vb.; ~35ms GPU / ~155ms CPU ilk ses); boştayken 0 MB." },
    { "tiny-voca-4.5m", "Ultra-Light", "超轻 CPU", "Ultra Hafif",
      "Featherweight 25 MB pure-CPU English TTS (31ms latency, 0 MB VRAM) for low-spec laptops and instant offline pronunciation.", "仅 25 MB 纯 CPU 极速英语朗读（31ms 延迟，0 显存占用），适合轻薄本与低配置设备即时离线发音。", "Yalnızca 25 MB saf CPU İngilizce TTS (31ms gecikme, 0 MB VRAM); düşük donanımlı cihazlar için anında çevrimdışı telaffuz." },
};

struct DictLangRow { const char* code; const char* en; const char* zh; const char* tr; };
constexpr DictLangRow kDictLangRows[] = {
    { "en", "English", "英语 (English)", "İngilizce (English)" },
    { "zh", "Chinese (中文)", "中文 (Chinese)", "Çince (中文)" },
    { "tr", "Turkish (Türkçe)", "土耳其语 (Türkçe)", "Türkçe" },
    { "ja", "Japanese (日本語)", "日语 (日本語)", "Japonca (日本語)" },
    { "ko", "Korean (한국어)", "韩语 (한국어)", "Korece (한국어)" },
    { "es", "Spanish (Español)", "西班牙语 (Español)", "İspanyolca (Español)" },
    { "fr", "French (Français)", "法语 (Français)", "Fransızca (Français)" },
    { "de", "German (Deutsch)", "德语 (Deutsch)", "Almanca (Deutsch)" },
    { "ru", "Russian (Русский)", "俄语 (Русский)", "Rusça (Русский)" },
    { "ar", "Arabic (العربية)", "阿拉伯语 (العربية)", "Arapça (العربية)" },
    { "pt", "Portuguese (Português)", "葡萄牙语 (Português)", "Portekizce (Português)" },
    { "it", "Italian (Italiano)", "意大利语 (Italiano)", "İtalyanca (Italiano)" },
    { "nl", "Dutch (Nederlands)", "荷兰语 (Nederlands)", "Felemenkçe (Nederlands)" },
    { "pl", "Polish (Polski)", "波兰语 (Polski)", "Lehçe (Polski)" },
    { "sv", "Swedish (Svenska)", "瑞典语 (Svenska)", "İsveççe (Svenska)" },
    { "el", "Greek (Ελληνικά)", "希腊语 (Greek)", "Yunanca (Greek)" },
    { "hi", "Hindi (हिन्दी)", "印地语 (Hindi)", "Hintçe (Hindi)" },
    { "cs", "Czech (Čeština)", "捷克语 (Czech)", "Çekçe (Czech)" },
    { "fi", "Finnish (Suomi)", "芬兰语 (Suomi)", "Fince (Suomi)" },
    { "hu", "Hungarian (Magyar)", "匈牙利语 (Magyar)", "Macarca (Magyar)" },
    { "da", "Danish (Dansk)", "丹麦语 (Dansk)", "Danca (Dansk)" },
    { "no", "Norwegian (Norsk)", "挪威语 (Norsk)", "Norveççe (Norsk)" },
    { "ro", "Romanian (Română)", "罗马尼亚语 (Română)", "Rumence (Română)" },
    { "uk", "Ukrainian (Українська)", "乌克兰语 (Ukrainian)", "Ukraynaca (Ukrainian)" },
    { "bg", "Bulgarian (Български)", "保加利亚语 (Bulgarian)", "Bulgarca (Bulgarian)" },
    { "ca", "Catalan (Català)", "加泰罗尼亚语 (Català)", "Katalanca (Català)" },
    { "id", "Indonesian (Bahasa Indonesia)", "印尼语 (Indonesian)", "Endonezce (Indonesian)" },
    { "la", "Latin (Latina)", "拉丁语 (Latina)", "Latince (Latina)" },
    { "hr", "Croatian (Hrvatski)", "克罗地亚语 (Hrvatski)", "Hırvatça (Hrvatski)" },
    { "sk", "Slovak (Slovenčina)", "斯洛伐克语 (Slovak)", "Slovakça (Slovak)" },
    { "sl", "Slovenian (Slovenščina)", "斯洛文尼亚语 (Slovenian)", "Slovence (Slovenian)" },
    { "sr", "Serbian (Српски)", "塞尔维亚语 (Serbian)", "Sırpça (Serbian)" },
    { "lt", "Lithuanian (Lietuvių)", "立陶宛语 (Lithuanian)", "Litvanca (Lithuanian)" },
    { "vi", "Vietnamese (Tiếng Việt)", "越南语 (Vietnamese)", "Vietnamca (Vietnamese)" },
    { "ku", "Kurdish (Kurdî)", "库尔德语 (Kurdish)", "Kürtçe (Kurdî)" },
    { "af", "Afrikaans", "南非荷兰语 (Afrikaans)", "Afrikaanca" },
    { "ga", "Irish (Gaeilge)", "爱尔兰语 (Gaeilge)", "İrlandaca (Gaeilge)" },
    { "cy", "Welsh (Cymraeg)", "威尔士语 (Cymraeg)", "Galce (Cymraeg)" },
    { "is", "Icelandic (Íslenska)", "冰岛语 (Íslenska)", "İzlandaca (Íslenska)" },
    { "eo", "Esperanto", "世界语 (Esperanto)", "Esperanto" },
    { "br", "Breton (Brezhoneg)", "布列塔尼语 (Breton)", "Bretonca (Brezhoneg)" },
    { "gd", "Scottish Gaelic (Gàidhlig)", "苏格兰盖尔语 (Gaelic)", "İskoç Galcesi (Gàidhlig)" },
    { "oc", "Occitan", "奥克语 (Occitan)", "Oksitanca (Occitan)" },
    { "sw", "Swahili (Kiswahili)", "斯瓦希里语 (Swahili)", "Svahili (Kiswahili)" },
    { "et", "Estonian (Eesti)", "爱沙尼亚语 (Estonian)", "Estonca (Eesti)" },
    { "lv", "Latvian (Latviešu)", "拉脱维亚语 (Latvian)", "Letonca (Latviešu)" },
    { "mk", "Macedonian (Македонски)", "马其顿语 (Macedonian)", "Makedonca (Macedonian)" },
    { "mg", "Malagasy", "马达加斯加语 (Malagasy)", "Malgaşça (Malagasy)" },
    { "nn", "Norwegian Nynorsk", "挪威语 (尼诺斯克)", "Norveççe (Nynorsk)" },
    { "sa", "Sanskrit (संस्कृतम्)", "梵语 (Sanskrit)", "Sanskritçe (Sanskrit)" },
    { "wo", "Wolof", "沃洛夫语 (Wolof)", "Volofça (Wolof)" },
    { "ast", "Asturian (Asturianu)", "阿斯图里亚斯语 (Asturian)", "Asturyasca (Asturianu)" },
    { "kha", "Khasi", "卡西语 (Khasi)", "Khasi dili (Khasi)" },
    { "rom", "Romani", "罗姆语 (Romani)", "Romanca (Romani)" },
    { "fa", "Persian (فارسی)", "波斯语 (Persian)", "Farsça (Persian)" },
    { "he", "Hebrew (עברית)", "希伯来语 (Hebrew)", "İbranice (Hebrew)" },
    { "th", "Thai (ไทย)", "泰语 (Thai)", "Tayca (Thai)" },
    { "ms", "Malay (Bahasa Melayu)", "马来语 (Malay)", "Malayca (Malay)" },
    { "sq", "Albanian (Shqip)", "阿尔巴尼亚语 (Albanian)", "Arnavutça (Shqip)" },
    { "bs", "Bosnian (Bosanski)", "波斯尼亚语 (Bosnian)", "Boşnakça (Bosanski)" },
    { "eu", "Basque (Euskara)", "巴斯克语 (Basque)", "Baskça (Euskara)" },
    { "gl", "Galician (Galego)", "加利西亚语 (Galician)", "Galiçyaca (Galego)" },
};

const char* pickLang3(UiLang lang, const char* en, const char* zh, const char* tr) {
    if (lang == UiLang::ZhHans || lang == UiLang::ZhHant) return zh;
    if (lang == UiLang::Tr) return tr;
    return en;
}

} // namespace

std::wstring localizedModelTierBadge(UiLang lang, const std::string& modelId, const std::string& fallback) {
    for (const auto& m : kModelL10n) {
        if (modelId == m.id) return utf8ToWide(pickLang3(lang, m.badgeEn, m.badgeZh, m.badgeTr));
    }
    return utf8ToWide(fallback);
}

std::wstring localizedModelSummary(UiLang lang, const std::string& modelId, const std::string& fallback) {
    for (const auto& m : kModelL10n) {
        if (modelId == m.id) return utf8ToWide(pickLang3(lang, m.descEn, m.descZh, m.descTr));
    }
    return utf8ToWide(fallback);
}

std::wstring localizedDictWordsLabel(UiLang lang, uint32_t headwords, const std::string& fallback) {
    if (headwords == 0) return utf8ToWide(fallback);
    if (lang == UiLang::ZhHans || lang == UiLang::ZhHant) {
        const bool hant = (lang == UiLang::ZhHant);
        if (headwords >= 10000) {
            uint32_t tenths = (headwords + 500) / 1000;
            std::wstring s = (hant ? L"約 " : L"约 ") + std::to_wstring(tenths / 10);
            if (tenths % 10 != 0 && tenths < 100) s += L"." + std::to_wstring(tenths % 10);
            return s + (hant ? L" 萬詞" : L" 万词");
        }
        return std::to_wstring(headwords) + (hant ? L" 詞" : L" 词");
    }
    if (lang == UiLang::Tr) {
        if (headwords >= 1000) {
            uint32_t tenths = (headwords + 50) / 100;
            std::wstring s = L"~" + std::to_wstring(tenths / 10);
            if (tenths % 10 != 0 && tenths < 1000) s += L"." + std::to_wstring(tenths % 10);
            return s + L"B sözcük";
        }
        return std::to_wstring(headwords) + L" sözcük";
    }
    return utf8ToWide(fallback);
}

std::wstring localizedDictSummary(UiLang lang, const std::string& dictId, uint32_t headwords, const std::string& fallback) {
    struct DictDesc { const char* id; const char* zhHans; const char* zhHant; const char* tr; };
    static constexpr DictDesc kCore[] = {
        { "ecdict-compact",
          "快速英汉/英英词典，含国际音标、考试标签与词形还原。",
          "快速英漢/英英詞典，含國際音標、考試標籤與詞形還原。",
          "IPA sesletim, sınav etiketleri ve kök bilgisi içeren hızlı İngilizce sözlük." },
        { "open-learner-dict",
          "开源学习型英汉双解词典（CC BY-SA 4.0），含双语例句、常见搭配、易错辨析与美/英音标。",
          "開源學習型英漢雙解詞典（CC BY-SA 4.0），含雙語例句、常見搭配、易錯辨析與美/英音標。",
          "Çift dilli örnekler, eşdizimler, kullanım notları ve ABD/BK IPA içeren açık kaynaklı öğrenci sözlüğü (CC BY-SA 4.0)." },
        { "ecdict-full",
          "完整 77 万词条英语词典，覆盖罕见学术、技术与专业词汇。",
          "完整 77 萬詞條英語詞典，覆蓋罕見學術、技術與專業詞彙。",
          "Akademik, teknik ve uzmanlık kelimelerini kapsayan 770B maddelik tam İngilizce sözlük." },
        { "cc-cedict",
          "社区维护的汉英词典，同时支持简繁体词头与汉语拼音。",
          "社群維護的漢英詞典，同時支援簡繁體詞頭與漢語拼音。",
          "Basitleştirilmiş/Geleneksel Çince ve Pinyin destekli topluluk Çince-İngilizce sözlüğü." },
    };
    if (lang == UiLang::ZhHans || lang == UiLang::ZhHant || lang == UiLang::Tr) {
        for (const auto& d : kCore) {
            if (dictId == d.id) {
                const char* s = (lang == UiLang::Tr) ? d.tr
                              : (lang == UiLang::ZhHant ? d.zhHant : d.zhHans);
                return utf8ToWide(s);
            }
        }
        if (dictId.rfind("freedict-", 0) == 0) {
            std::wstring words = localizedDictWordsLabel(lang, headwords, "");
            if (lang == UiLang::Tr) return L"FreeDict açık kaynaklı iki dilli StarDict sözlüğü (" + words + L").";
            return (lang == UiLang::ZhHant ? L"FreeDict 開源雙語 StarDict 詞典（"
                                           : L"FreeDict 开源双语 StarDict 词典（") + words + L"）。";
        }
    }
    return utf8ToWide(fallback);
}

std::wstring localizedDictLanguageName(UiLang lang, const std::string& isoCode) {
    std::string c = toLowerAscii(trimAscii(isoCode));
    if (c.empty() || c == "all" || c == "*") return trW(lang, StrId::DlgDictAllLanguages);
    for (const auto& r : kDictLangRows) {
        if (c == r.code) return utf8ToWide(pickLang3(lang, r.en, r.zh, r.tr));
    }
    for (char& ch : c) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return utf8ToWide(c);
}

} // namespace hoverdict
