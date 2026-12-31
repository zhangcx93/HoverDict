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

namespace {

// Order matches UiLang enum: En, ZhHans, ZhHant, Tr, Ja, Ko, Es, Fr, De, Ru, Ar, Pt, It
struct DemoLangRow {
    const char* code;
    const char* names[kUiLangCount];
};

constexpr DemoLangRow kDemoLangRows[] = {
    { "en-us", { "English (US)", "美式英语", "美式英語", "İngilizce (ABD)", "英語 (米)", "영어 (미국)", "Inglés (EE. UU.)", "Anglais (É.-U.)", "Englisch (US)", "Английский (США)", "الإنجليزية (أمريكي)", "Inglês (EUA)", "Inglese (USA)" } },
    { "en-gb", { "English (UK)", "英式英语", "英式英語", "İngilizce (BK)", "英語 (英)", "영어 (영국)", "Inglés (R. U.)", "Anglais (R.-U.)", "Englisch (UK)", "Английский (Брит.)", "الإنجليزية (بريطاني)", "Inglês (R. U.)", "Inglese (UK)" } },
    { "zh-cn", { "Chinese", "简体中文", "簡體中文", "Çince", "中国語 (簡)", "중국어 (간체)", "Chino", "Chinois", "Chinesisch", "Китайский", "الصينية", "Chinês", "Cinese" } },
    { "zh-tw", { "Trad. Chinese", "繁体中文", "繁體中文", "Çince (Gel.)", "中国語 (繁)", "중국어 (번체)", "Chino (trad.)", "Chinois (trad.)", "Chinesisch (Trad.)", "Китайский (трад.)", "الصينية (تقليدية)", "Chinês (trad.)", "Cinese (trad.)" } },
    { "ja",    { "Japanese", "日语", "日語", "Japonca", "日本語", "일본어", "Japonés", "Japonais", "Japanisch", "Японский", "اليابانية", "Japonês", "Giapponese" } },
    { "ko",    { "Korean", "韩语", "韓語", "Korece", "韓国語", "한국어", "Coreano", "Coréen", "Koreanisch", "Корейский", "الكورية", "Coreano", "Coreano" } },
    { "es",    { "Spanish", "西班牙语", "西班牙語", "İspanyolca", "スペイン語", "스페인어", "Español", "Espagnol", "Spanisch", "Испанский", "الإسبانية", "Espanhol", "Spagnolo" } },
    { "fr",    { "French", "法语", "法語", "Fransızca", "フランス語", "프랑스어", "Francés", "Français", "Französisch", "Французский", "الفرنسية", "Francês", "Francese" } },
    { "de",    { "German", "德语", "德語", "Almanca", "ドイツ語", "독일어", "Alemán", "Allemand", "Deutsch", "Немецкий", "الألمانية", "Alemão", "Tedesco" } },
    { "ru",    { "Russian", "俄语", "俄語", "Rusça", "ロシア語", "러시아어", "Ruso", "Russe", "Russisch", "Русский", "الروسية", "Russo", "Russo" } },
    { "tr",    { "Turkish", "土耳其语", "土耳其語", "Türkçe", "トルコ語", "터키어", "Turco", "Turc", "Türkisch", "Турецкий", "التركية", "Turco", "Turco" } },
    { "ar",    { "Arabic", "阿拉伯语", "阿拉伯語", "Arapça", "アラビア語", "아랍어", "Árabe", "Arabe", "Arabisch", "Арабский", "العربية", "Árabe", "Arabo" } },
    { "pt",    { "Portuguese", "葡萄牙语", "葡萄牙語", "Portekizce", "ポルトガル語", "포르투갈어", "Portugués", "Portugais", "Portugiesisch", "Португальский", "البرتغالية", "Português", "Portoghese" } },
    { "it",    { "Italian", "意大利语", "義大利語", "İtalyanca", "イタリア語", "이탈리아어", "Italiano", "Italien", "Italienisch", "Итальянский", "الإيطالية", "Italiano", "Italiano" } },
};

const char* pickAll13(UiLang lang, const char* const (&vals)[kUiLangCount]) {
    const size_t idx = static_cast<size_t>(lang);
    return (idx < kUiLangCount && vals[idx] && vals[idx][0] != '\0') ? vals[idx] : vals[0];
}

std::string normalizeBcp47ToDemoCode(const std::string& raw) {
    std::string lo = toLowerAscii(trimAscii(raw));
    for (char& ch : lo) if (ch == '_') ch = '-';
    if (lo == "en-us" || lo == "en") return "en-us";
    if (lo == "en-gb" || lo == "en-uk") return "en-gb";
    if (lo == "zh-tw" || lo == "zh-hk" || lo == "zh-mo" || lo == "zh-hant") return "zh-tw";
    if (lo.rfind("zh", 0) == 0) return "zh-cn";
    const size_t dash = lo.find('-');
    const std::string prefix = (dash == std::string::npos) ? lo : lo.substr(0, dash);
    for (const auto& r : kDemoLangRows) {
        if (lo == r.code || prefix == r.code) return r.code;
    }
    return {};
}

std::string localizeVoiceTrait(UiLang lang, const std::string& raw) {
    if (raw.empty()) return {};
    const bool zhS = (lang == UiLang::ZhHans);
    const bool zhT = (lang == UiLang::ZhHant);
    const bool zh = zhS || zhT;
    if (!zh && lang != UiLang::Ja && lang != UiLang::Ko && lang != UiLang::Tr) return raw;

    struct TraitMap { const char* en; const char* zhS; const char* zhT; const char* ja; const char* ko; const char* tr; };
    static constexpr TraitMap kTraits[] = {
        { "Firm", "沉稳", "沉穩", "落ち着いた", "단호함", "Kararlı" },
        { "Bright", "清亮", "清亮", "明るい", "밝음", "Parlak" },
        { "Upbeat", "轻快", "輕快", "軽快", "경쾌함", "Neşeli" },
        { "Informative", "清晰干练", "清晰幹練", "明瞭", "명확함", "Bilgilendirici" },
        { "Excitable", "活力充沛", "活力充沛", "活発", "활기참", "Heyecanlı" },
        { "Youthful", "青春", "青春", "若々しい", "젊은 톤", "Genç" },
        { "Breezy", "轻松自然", "輕鬆自然", "爽やか", "산뜻함", "Ferah" },
        { "Easy-going", "随和自然", "隨和自然", "気さく", "편안함", "Rahat" },
        { "Breathy", "柔和气声", "柔和氣聲", "柔らか", "부드러움", "Yumuşak" },
        { "Clear", "清澈", "清澈", "クリア", "또렷함", "Net" },
        { "Smooth", "顺滑圆润", "順滑圓潤", "滑らか", "매끄러움", "Akıcı" },
        { "Gravelly", "低沉磁性", "低沉磁性", "低音", "중저음", "Tok" },
        { "Soft", "轻柔", "輕柔", "ソフト", "부드러움", "Yumuşak" },
        { "Even", "平稳均衡", "平穩均衡", "安定", "안정적", "Dengeli" },
        { "Mature", "成熟稳重", "成熟穩重", "大人びた", "성숙함", "Olgun" },
        { "Forward", "明朗大方", "明朗大方", "はっきり", "선명함", "Doğrudan" },
        { "Friendly", "亲切友好", "親切友好", "親しみやすい", "친근함", "Samimi" },
        { "Casual", "日常自然", "日常自然", "カジュアル", "자연스러움", "Günlük" },
        { "Gentle", "温柔", "溫柔", "穏やか", "온화함", "Nazik" },
        { "Lively", "生动活泼", "生動活潑", "生き生き", "생동감", "Canlı" },
        { "Knowledgeable", "知性专业", "知性專業", "知的", "지적임", "Bilgili" },
        { "Warm", "温暖", "溫暖", "温かみ", "따뜻함", "Sıcak" },
        { "Warm & friendly", "温暖亲切", "溫暖親切", "温かく親しみやすい", "따뜻하고 친근함", "Sıcak ve samimi" },
        { "Natural & clear (HD)", "自然清澈 (高清)", "自然清澈 (高畫質)", "自然でクリア (HD)", "자연스럽고 선명함 (HD)", "Doğal ve net (HD)" },
        { "Warm & clear (HD)", "温暖清晰 (高清)", "溫暖清晰 (高畫質)", "温かくクリア (HD)", "따뜻하고 선명함 (HD)", "Sıcak ve net (HD)" },
        { "Balanced & clear", "均衡清晰", "均衡清晰", "バランス良好", "균형 잡히고 선명함", "Dengeli ve net" },
        { "Crisp & conversational", "清脆对话感", "清脆對話感", "会話的", "자연스러운 대화체", "Canlı ve doğal" },
        { "Expressive & lyrical", "富有表现力", "富有表現力", "表現豊か", "표현력 풍부함", "Etkileyici" },
        { "Smooth & resonant", "圆润浑厚", "圓潤渾厚", "響きのある", "부드럽고 울림 있음", "Akıcı ve güçlü" },
        { "Expressive & British", "英伦表现力", "英倫表現力", "イギリス風", "영국식 억양", "İngiliz aksanlı" },
        { "Bright & energetic", "明亮活力", "明亮活力", "明るく元気", "밝고 활기참", "Parlak ve enerjik" },
        { "Deep & authoritative", "低沉稳重", "低沉穩重", "深く落ち着いた", "깊고 중후함", "Derin ve güçlü" },
        { "Calm & thoughtful", "沉静温和", "沉靜溫和", "落ち着いて穏やか", "차분하고 사려 깊음", "Sakin ve dengeli" },
        { "Soft & gentle", "轻柔舒缓", "輕柔舒緩", "柔らかく優しい", "부드럽고 온화함", "Yumuşak ve nazik" },
        { "Versatile & rhythmic", "自然流畅", "自然流暢", "万能で自然", "유연하고 리듬감 있음", "Çok yönlü ve akıcı" },
        { "Flagship · Multilingual & Dialects", "旗舰 · 多语种与方言", "旗艦 · 多語種與方言", "フラッグシップ・多言語", "플래그십 · 다국어", "Amiral · Çok dilli" },
        { "Warm · Multilingual & Dialects", "温暖 · 多语种与方言", "溫暖 · 多語種與方言", "温かみ・多言語", "따뜻함 · 다국어", "Sıcak · Çok dilli" },
        { "Expressive · Multilingual & Dialects", "表现力 · 多语种与方言", "表現力 · 多語種與方言", "表現豊か・多言語", "표현력 · 다국어", "Etkileyici · Çok dilli" },
        { "Warm flagship", "温暖旗舰", "溫暖旗艦", "温かみフラッグシップ", "따뜻한 대표 음색", "Sıcak amiral" },
        { "Clear & natural", "清晰自然", "清晰自然", "自然でクリア", "선명하고 자연스러움", "Net ve doğal" },
        { "Calm narrator", "沉稳旁白", "沉穩旁白", "落ち着いた語り", "차분한 내레이션", "Sakin anlatıcı" },
        { "Soft & smooth", "柔和顺滑", "柔和順滑", "滑らかで柔らか", "부드럽고 매끄러움", "Yumuşak ve akıcı" },
        { "Crisp", "清脆", "清脆", "歯切れよい", "또렷함", "Canlı" },
        { "Balanced", "均衡", "均衡", "バランス良好", "균형 잡힘", "Dengeli" },
        { "Expressive", "富有表现力", "富有表現力", "表現豊か", "표현력 풍부함", "Etkileyici" },
        { "Conversational", "日常对话", "日常對話", "会話的", "대화체", "Sohbet tarzı" },
        { "Calm", "沉稳", "沉穩", "落ち着いた", "차분함", "Sakin" },
        { "Warm & steady", "温暖稳重", "溫暖穩重", "温かく安定", "따뜻하고 안정적", "Sıcak ve dengeli" },
        { "Resonant", "浑厚", "渾厚", "響きのある", "울림 있음", "Güçlü" },
        { "Energetic", "活力", "活力", "エネルギッシュ", "활기참", "Enerjik" },
        { "Natural", "自然", "自然", "自然", "자연스러움", "Doğal" },
        { "Deep", "低沉", "低沉", "低音", "저음", "Derin" },
        { "British flagship", "英式旗舰", "英式旗艦", "イギリス英語フラッグシップ", "영국식 대표 음색", "İngiliz amiral" },
        { "British clear", "清晰", "清晰", "クリア", "선명함", "Net" },
        { "British warm", "温暖", "溫暖", "温かみ", "따뜻함", "Sıcak" },
        { "British bright", "清亮", "清亮", "明るい", "밝음", "Parlak" },
        { "British narrator", "旁白", "旁白", "語り", "내레이션", "Anlatıcı" },
        { "British crisp", "清脆", "清脆", "歯切れよい", "또렷함", "Canlı" },
        { "British expressive", "表现力", "表現力", "表現豊か", "표현력", "Etkileyici" },
        { "British deep", "低沉", "低沉", "低音", "저음", "Derin" },
        { "19 Languages · Default", "19 语种 · 默认", "19 語種 · 預設", "19言語・既定", "19개 언어 · 기본", "19 Dil · Varsayılan" },
        { "19 Languages", "19 语种", "19 語種", "19言語", "19개 언어", "19 Dil" },
        { "Ultra-light CPU English", "超轻纯 CPU 英语", "超輕純 CPU 英語", "超軽量 CPU 英語", "초경량 CPU 영어", "Ultra hafif CPU İngilizce" },
        { "Premium", "高音质", "高音質", "プレミアム", "프리미엄", "Premium" },
        { "Enhanced", "增强音质", "增強音質", "高品質", "향상됨", "Gelişmiş" },
        { "Automatically matches utterance language", "自动按朗读语种匹配系统音色", "自動依朗讀語種匹配系統音色", "発話言語に合わせて自動選択", "언어에 맞춰 자동 선택", "Dile göre otomatik eşleştirir" },
        { "Follows English Accent setting", "跟随美/英式口音设置自动切换", "跟隨美/英式口音設定自動切換", "英語アクセント設定に連動", "영어 억양 설정에 따라 자동 선택", "İngilizce aksan ayarını izler" },
        { "Abby/Emily for EN · Longan Lingxin for ZH/JA/KO+", "英语用 Abby/Emily · 中日韩等多语用龙安灵心", "英語用 Abby/Emily · 中日韓等多語用龍安靈心", "英語は Abby/Emily・多言語は龍安霊心", "영어 Abby/Emily · 다국어 룽안링신", "İngilizce Abby/Emily · Çok dilli Longan Lingxin" },
        { "Uses the GGUF model's built-in voice", "使用当前 GGUF 模型内置默认音色", "使用目前 GGUF 模型內建預設音色", "GGUF モデルの既定音声を使用", "GGUF 모델 기본 음성 사용", "GGUF modelinin varsayılan sesini kullanır" },
    };
    for (const auto& t : kTraits) {
        if (raw == t.en) {
            if (zhS) return t.zhS;
            if (zhT) return t.zhT;
            if (lang == UiLang::Ja) return t.ja;
            if (lang == UiLang::Ko) return t.ko;
            if (lang == UiLang::Tr) return t.tr;
        }
    }
    return raw;
}

} // namespace

std::wstring localizedDemoLanguageName(UiLang lang, const std::string& demoLangCode) {
    const std::string key = normalizeBcp47ToDemoCode(demoLangCode);
    for (const auto& r : kDemoLangRows) {
        if (key == r.code) return utf8ToWide(pickAll13(lang, r.names));
    }
    std::string prefix = toLowerAscii(trimAscii(demoLangCode));
    const size_t dash = prefix.find_first_of("-_");
    if (dash != std::string::npos) prefix = prefix.substr(0, dash);
    return localizedDictLanguageName(lang, prefix);
}

std::wstring localizedTtsVoiceSubtitle(UiLang lang,
                                       const std::string& gender,
                                       const std::string& styleTag,
                                       const std::string& languageTag,
                                       bool isAuto) {
    static constexpr const char* kFemale[kUiLangCount] = {
        "Female", "女声", "女聲", "Kadın", "女性", "여성", "Femenina", "Féminine", "Weiblich", "Женский", "أنثى", "Feminina", "Femminile"
    };
    static constexpr const char* kMale[kUiLangCount] = {
        "Male", "男声", "男聲", "Erkek", "男性", "남성", "Masculina", "Masculine", "Männlich", "Мужской", "ذكر", "Masculina", "Maschile"
    };
    static constexpr const char* kNeutral[kUiLangCount] = {
        "Neutral", "中性", "中性", "Nötr", "ニュートラル", "중성", "Neutra", "Neutre", "Neutral", "Нейтральный", "محايد", "Neutra", "Neutra"
    };
    static constexpr const char* kMultilingual[kUiLangCount] = {
        "Multilingual", "多语种", "多語種", "Çok dilli", "多言語", "다국어", "Multilingüe", "Multilingue", "Mehrsprachig", "Мультиязычный", "متعدد اللغات", "Multilíngue", "Multilingua"
    };

    std::wstring out;
    auto appendW = [&](const std::wstring& s) {
        if (s.empty()) return;
        if (!out.empty()) out += L" \x00B7 ";
        out += s;
    };

    const std::string gLow = toLowerAscii(trimAscii(gender));
    if (gLow == "female")       appendW(utf8ToWide(pickAll13(lang, kFemale)));
    else if (gLow == "male")    appendW(utf8ToWide(pickAll13(lang, kMale)));
    else if (gLow == "neutral") appendW(utf8ToWide(pickAll13(lang, kNeutral)));

    const bool redundantLangStyle = !languageTag.empty() &&
        (styleTag == "American English" || styleTag == "Native American English" ||
         styleTag == "British English" || styleTag == "Native British English");
    if (!styleTag.empty() && !redundantLangStyle) {
        appendW(utf8ToWide(localizeVoiceTrait(lang, styleTag)));
    }

    if (!languageTag.empty()) {
        appendW(localizedDemoLanguageName(lang, languageTag));
    } else if (!isAuto &&
               styleTag.find("Multilingual") == std::string::npos &&
               styleTag.find("Languages") == std::string::npos &&
               styleTag.find("English") == std::string::npos) {
        appendW(utf8ToWide(pickAll13(lang, kMultilingual)));
    }
    return out;
}

} // namespace hoverdict
