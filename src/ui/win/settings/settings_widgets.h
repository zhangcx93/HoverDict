#pragma once

#include "ai/model_manager.h"
#include "common/i18n.h"
#include "common/types.h"
#include "dict/dict_downloader.h"
#include "ui/win/d2d_widgets.h"

#include <windows.h>

#include <atomic>
#include <deque>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace hoverdict {
namespace settings_ui {

// Thread-safe async result mailbox shared by SettingsWindow and modal dialogs.
template <typename Msg>
class AsyncMailbox {
public:
    explicit AsyncMailbox(UINT wakeMsg) : wakeMsg_(wakeMsg) {}

    void attach(HWND h) {
        hwnd_.store(h, std::memory_order_release);
        if (!h || isCancelled()) return;
        bool hasPending = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            hasPending = !items_.empty();
        }
        if (hasPending) PostMessageW(h, wakeMsg_, 0, 0);
    }
    void cancel() {
        cancelled_.store(true, std::memory_order_release);
        hwnd_.store(nullptr, std::memory_order_release);
    }
    bool isCancelled() const { return cancelled_.load(std::memory_order_acquire); }
    std::atomic<bool>* cancelFlag() { return &cancelled_; }

    void post(Msg m) {
        if (isCancelled()) return;
        {
            std::lock_guard<std::mutex> lock(mu_);
            items_.push_back(std::move(m));
        }
        wake();
    }

    template <typename MatchLastPred>
    void postCoalesced(Msg m, MatchLastPred matchLast) {
        if (isCancelled()) return;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!items_.empty() && matchLast(items_.back())) {
                items_.back() = std::move(m);
            } else {
                items_.push_back(std::move(m));
            }
        }
        wake();
    }

    std::deque<Msg> drain() {
        std::deque<Msg> batch;
        std::lock_guard<std::mutex> lock(mu_);
        batch.swap(items_);
        return batch;
    }

private:
    void wake() const {
        HWND h = hwnd_.load(std::memory_order_acquire);
        if (h) PostMessageW(h, wakeMsg_, 0, 0);
    }

    UINT wakeMsg_ = WM_APP;
    std::atomic<bool> cancelled_{ false };
    std::atomic<HWND> hwnd_{ nullptr };
    std::mutex mu_;
    std::deque<Msg> items_;
};

// Tracks short-lived background tasks without `.detach()`: automatically reaps finished threads
// on spawn, supports non-blocking handoff from child modal dialogs to parent SettingsWindow so
// closing a modal never freezes the UI thread, and joins all remaining workers at shutdown.
class JoinableTaskGroup {
public:
    ~JoinableTaskGroup() { joinAll(); }

    template <typename Fn>
    void spawn(Fn&& fn) {
        std::vector<std::thread> finished;
        auto doneFlag = std::make_shared<std::atomic<bool>>(false);
        std::thread worker([doneFlag, f = std::forward<Fn>(fn)]() mutable {
            f();
            doneFlag->store(true, std::memory_order_release);
        });
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (size_t i = 0; i < slots_.size(); ) {
                if (slots_[i].done->load(std::memory_order_acquire)) {
                    finished.push_back(std::move(slots_[i].th));
                    slots_.erase(slots_.begin() + static_cast<std::ptrdiff_t>(i));
                } else {
                    ++i;
                }
            }
            slots_.push_back({ std::move(worker), std::move(doneFlag) });
        }
        for (auto& t : finished) {
            if (t.joinable()) t.join();
        }
    }

    void adoptFrom(JoinableTaskGroup& child) {
        if (&child == this) return;
        std::vector<Slot> moved;
        {
            std::lock_guard<std::mutex> lk(child.mu_);
            moved.swap(child.slots_);
        }
        if (moved.empty()) return;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto& s : moved) slots_.push_back(std::move(s));
        }
        reapFinished();
    }

    void reapFinished() {
        std::vector<std::thread> finished;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (size_t i = 0; i < slots_.size(); ) {
                if (slots_[i].done->load(std::memory_order_acquire)) {
                    finished.push_back(std::move(slots_[i].th));
                    slots_.erase(slots_.begin() + static_cast<std::ptrdiff_t>(i));
                } else {
                    ++i;
                }
            }
        }
        for (auto& t : finished) {
            if (t.joinable() && t.get_id() != std::this_thread::get_id()) t.join();
        }
    }

    void joinAll() {
        std::vector<Slot> batch;
        {
            std::lock_guard<std::mutex> lk(mu_);
            batch.swap(slots_);
        }
        for (auto& s : batch) {
            if (s.th.joinable() && s.th.get_id() != std::this_thread::get_id()) {
                s.th.join();
            }
        }
    }

private:
    struct Slot {
        std::thread th;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::mutex mu_;
    std::vector<Slot> slots_;
};

// Reusable Win32 child EDIT control manager: creation, subclassing, DPI font, theme brushes, layout.
class NativeEditHost {
public:
    struct Callbacks {
        std::function<void(HWND)> onEnter;
        std::function<void()> onEscape;
        std::function<void()> onFocusChanged;
    };

    ~NativeEditHost() { resetResources(); }

    void attach(HWND parent, HINSTANCE hInst, Callbacks cb = {});
    HWND createEdit(int id, DWORD extraStyle, const wchar_t* cue = nullptr);
    void setCue(HWND h, const std::wstring& cue) const;

    void updateTheme(bool dark);
    LRESULT handleCtlColor(HDC hdc, HWND ctrl, bool dark) const;
    void ensureFont(float dpiScale, UiLang uiLang);

    void beginBatch() const;
    void endBatch() const;
    void place(HWND h,
               const RectF& frameDoc,
               float dpiScale,
               bool visible,
               bool enabled = true,
               float rightReserve = 10.0f,
               float scrollY = 0.0f,
               float clipTop = -1e9f,
               float clipBot = 1e9f,
               const RectF* occluder = nullptr) const;

    bool focusAt(std::initializer_list<std::pair<RectF, HWND>> fields, float x, float yDoc) const;
    void destroyEdits();
    void resetResources();

private:
    struct EditSlot {
        HWND hwnd = nullptr;
        bool known = false;
        bool visible = false;
        bool enabled = true;
        int x = 0;
        int y = 0;
        int w = 0;
        int h = 0;
    };

    static LRESULT CALLBACK subProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                    UINT_PTR uid, DWORD_PTR refData);

    HWND parent_ = nullptr;
    HINSTANCE hInst_ = nullptr;
    Callbacks cb_;
    mutable std::vector<EditSlot> edits_;
    mutable HDWP hdwp_ = nullptr;

    HFONT font_ = nullptr;
    float fontDpi_ = 0.0f;
    UiLang fontLang_ = UiLang::En;
    int editHeightPx_ = 20;
    HBRUSH bgBrush_ = nullptr;
    HBRUSH disabledBgBrush_ = nullptr;
};

struct DropdownItem {
    std::string id;
    std::wstring title;
    std::wstring subtitle;
    bool selected = false;
};

// Reusable scrollable Direct2D dropdown overlay menu (used by SettingsWindow & DictCatalogDialog).
class DropdownOverlay {
public:
    void open(int tag,
              std::vector<DropdownItem> items,
              const RectF& anchorWinRect,
              float minLeft,
              float maxRight,
              float minTop,
              float maxBottom,
              float itemH,
              bool twoLine,
              float maxH = 280.0f,
              float minW = 220.0f);
    bool close();

    bool isOpen() const { return open_; }
    int tag() const { return tag_; }
    const RectF& rect() const { return rect_; }
    int hoverIdx() const { return hoverIdx_; }
    const std::vector<DropdownItem>& items() const { return items_; }

    bool clearHover();
    bool handleMouseMove(float x, float y);
    int hitTest(float x, float y) const;
    bool handleWheel(int delta);
    void render(const ui::UiPainter& p) const;

private:
    bool open_ = false;
    int tag_ = 0;
    bool twoLine_ = false;
    float itemH_ = 32.0f;
    std::vector<DropdownItem> items_;
    RectF rect_{};
    int hoverIdx_ = -1;
    float scrollY_ = 0.0f;
    float maxScrollY_ = 0.0f;
};

// Shared notice color mapping (0/1=accent, 2=success, 3=warning) and download progress helper.
inline ID2D1Brush* noticeBrush(const ui::UiPainter& p, int kind) {
    if (kind == 2) return p.br.success.Get();
    if (kind == 3) return p.br.warning.Get();
    return p.br.accentTxt.Get();
}

inline float calcProgressFrac(uint64_t done, uint64_t total, float fallback = 0.0f) {
    if (total == 0) return fallback;
    double r = static_cast<double>(done) / static_cast<double>(total);
    return static_cast<float>(r < 0.0 ? 0.0 : (r > 1.0 ? 1.0 : r));
}

// Background-worker-only disk scan gateways (MUST NEVER be called on the Win32 UI thread).
struct InstalledModelScanResult {
    std::vector<InstalledModel> models;
    uint64_t totalStorageBytes = 0;
    uint64_t freeDiskBytes = 0;
};

struct InstalledDictScanResult {
    std::unordered_set<std::string> installedSpecIds;
    std::vector<std::string> installedPaths;
};

InstalledModelScanResult scanModelsOnWorker(ModelManager* mgr, bool queryFreeDisk = false);
InstalledDictScanResult scanInstalledDictsOnWorker(DictDownloader* downloader,
                                                   const std::vector<OfficialDictSpec>& catalog,
                                                   const std::vector<std::string>& existingDictPaths);
std::unordered_map<std::string, uint64_t> statDictFileSizesOnWorker(const std::vector<std::string>& paths);

} // namespace settings_ui
} // namespace hoverdict
