#pragma once

#include "ai/local_runtime.h"
#include "common/i18n.h"
#include "common/types.h"
#include "ui/settings/native_modal_dialog.h"

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace hoverdict {

struct AdvancedSettingsDraft {
    std::string accelMode = "auto";  // "auto", "gpu", "npu", "cpu"
    std::string accelDevice;
    std::string flashAttn = "auto";  // "auto", "on", "off"
    int gpuLayers = 99;
    int ctxSize = 4096;
    int port = 18080;
    int translatePort = 18081;
    int cpuThreads = 0;
    std::string serverExe = "runtime/llama-server.exe";

    bool visionEnabled = true;
    int timeoutMs = 20000;

    std::string hfMirrorUrl = "https://huggingface.co";
    std::string hfToken;

    // Read-only context for "Test Active Server"
    AiProvider activeProvider = AiProvider::BuiltinLocal;
    std::string activeProviderLabel;
    std::string testEndpoint;
    std::string testModel;
    std::string testApiKey;
};

// Real native Win32 modal popup for Advanced AI & Runtime Settings
class AdvancedSettingsDialog : public NativeModalDialogBase {
public:
    using AcceptCallback = std::function<void(const AdvancedSettingsDraft&)>;
    using ClosedCallback = std::function<void()>;

    ~AdvancedSettingsDialog() override;

    bool show(HINSTANCE hInst,
              HWND owner,
              bool dark,
              const AdvancedSettingsDraft& initial,
              const HardwareAccelInventory& hwInv,
              AcceptCallback onAccept,
              ClosedCallback onClosed = nullptr,
              UiLang uiLang = UiLang::En);

    void updateHardwareInventory(const HardwareAccelInventory& hwInv);

private:
    struct AsyncMsg {
        enum class Type { TestConn, HwProbe } type = Type::TestConn;
        bool ok = false;
        std::string text;
        HardwareAccelInventory hwInv;
    };
    struct Mailbox {
        std::atomic<bool> cancelled{ false };
        std::atomic<HWND> hwnd{ nullptr };
        std::mutex mu;
        std::deque<AsyncMsg> items;
    };

    void onCreateControls() override;
    void onDestroyControls() override;
    void onComputeLayout() override;
    void onPositionEdits() override;
    void onRender(const ui::UiPainter& p) override;
    void onClickTarget(const ClickTarget& ct) override;
    bool onClickEditFrame(float x, float y) override;
    void onAsyncWake() override;
    void onDialogClosed() override;

    void startHwProbe(const std::string& serverExe);
    void startTestConnection();
    AdvancedSettingsDraft collectDraft() const;

    AdvancedSettingsDraft draft_;
    HardwareAccelInventory hwInv_;
    UiLang uiLang_ = UiLang::En;
    AcceptCallback onAccept_;
    ClosedCallback onClosed_;
    std::shared_ptr<Mailbox> mailbox_;

    int accelIdx_ = 0;      // 0=Auto, 1=GPU, 2=NPU, 3=CPU Only
    int flashAttnIdx_ = 0;  // 0=Auto, 1=On, 2=Off
    bool visionOn_ = true;

    std::wstring statusText_;
    int statusKind_ = 0;

    HWND edGpuLayers_ = nullptr;
    HWND edCtxSize_ = nullptr;
    HWND edPort_ = nullptr;
    HWND edTransPort_ = nullptr;
    HWND edDevice_ = nullptr;
    HWND edCpuThreads_ = nullptr;
    HWND edServerExe_ = nullptr;
    HWND edTimeoutMs_ = nullptr;
    HWND edHfMirror_ = nullptr;
    HWND edHfToken_ = nullptr;

    RectF rCardRuntime_{};
    RectF rSecRuntime_{};
    RectF rHwHint1_{};
    RectF rHwHint2_{};

    RectF rCardVision_{};
    RectF rSecVision_{};
    RectF rTimeoutRowLbl_{};

    RectF rCardHf_{};
    RectF rSecHf_{};

    RectF rFooterStatus_{};

    ui::LabeledField fGpuLayers_{};
    ui::LabeledField fCtxSize_{};
    ui::LabeledField fPort_{};
    ui::LabeledField fTransPort_{};
    ui::LabeledField fDevice_{};
    ui::LabeledField fFlashAttn_{};
    ui::LabeledField fCpuThreads_{};
    ui::LabeledField fServerExe_{};
    ui::LabeledField fHfMirror_{};
    ui::LabeledField fHfToken_{};

    RectF rEdGpuLayers_{};
    RectF rEdCtxSize_{};
    RectF rEdPort_{};
    RectF rEdTransPort_{};
    RectF rEdDevice_{};
    RectF rEdCpuThreads_{};
    RectF rEdServerExe_{};
    RectF rEdTimeoutMs_{};
    RectF rEdHfMirror_{};
    RectF rEdHfToken_{};
};

} // namespace hoverdict
