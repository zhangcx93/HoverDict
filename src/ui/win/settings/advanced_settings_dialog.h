#pragma once

#include "ai/local_runtime.h"
#include "common/i18n.h"
#include "common/types.h"
#include "ui/win/settings/native_modal_dialog.h"

#include <functional>
#include <memory>
#include <string>

namespace hoverdict {

struct AdvancedSettingsDraft {
    ManagedLlamaConfig llama;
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

    void onCreateControls() override;
    void onDestroyControls() override;
    void onComputeLayout() override;
    void onPositionEdits() override;
    void onRender(const ui::UiPainter& p) override;
    void onClickTarget(const ClickTarget& ct) override;
    bool onClickEditFrame(float x, float y) override;
    void onAsyncWake() override;

    void startHwProbe(const std::string& serverExe);
    void startTestConnection();
    AdvancedSettingsDraft collectDraft() const;

    AdvancedSettingsDraft draft_;
    HardwareAccelInventory hwInv_;
    AcceptCallback onAccept_;
    std::shared_ptr<settings_ui::AsyncMailbox<AsyncMsg>> mailbox_;

    int accelIdx_ = 0;      // 0=Auto, 1=GPU, 2=NPU, 3=CPU Only
    int flashAttnIdx_ = 0;  // 0=Auto, 1=On, 2=Off
    bool visionOn_ = true;

    std::wstring statusText_;
    int statusKind_ = 0;

    HWND edGpuLayers_ = nullptr, edCtxSize_ = nullptr, edPort_ = nullptr, edTransPort_ = nullptr;
    HWND edDevice_ = nullptr, edCpuThreads_ = nullptr, edServerExe_ = nullptr;
    HWND edTimeoutMs_ = nullptr, edHfMirror_ = nullptr, edHfToken_ = nullptr;

    RectF rCardRuntime_{}, rSecRuntime_{}, rHwHint1_{}, rHwHint2_{};
    RectF rCardVision_{}, rSecVision_{}, rTimeoutRowLbl_{}, rEdTimeoutMs_{};
    RectF rCardHf_{}, rSecHf_{}, rFooterStatus_{};

    ui::LabeledField fGpuLayers_{}, fCtxSize_{}, fPort_{}, fTransPort_{};
    ui::LabeledField fDevice_{}, fFlashAttn_{}, fCpuThreads_{}, fServerExe_{};
    ui::LabeledField fHfMirror_{}, fHfToken_{};
};

} // namespace hoverdict
