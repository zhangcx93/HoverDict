#pragma once

#include "ai/model_manager.h"
#include "common/i18n.h"
#include "ui/settings/native_modal_dialog.h"

#include <functional>
#include <string>

namespace hoverdict {

// Real native Win32 modal popup for Adding a Local GGUF Model
class AddManualModelDialog : public NativeModalDialogBase {
public:
    using SubmitCallback = std::function<bool(const std::string& name,
                                              const std::string& modelPath,
                                              const std::string& mmprojPath,
                                              ModelRole role,
                                              bool isDedicatedMt,
                                              std::string& outError)>;
    using ClosedCallback = std::function<void()>;

    bool show(HINSTANCE hInst,
              HWND owner,
              bool dark,
              SubmitCallback onSubmit,
              ClosedCallback onClosed = nullptr,
              UiLang uiLang = UiLang::En);

private:
    void onCreateControls() override;
    void onDestroyControls() override;
    void onComputeLayout() override;
    void onPositionEdits() override;
    void onRender(const ui::UiPainter& p) override;
    void onClickTarget(const ClickTarget& ct) override;
    bool onClickEditFrame(float x, float y) override;
    void onEditEnter(HWND editHwnd) override;
    void onDialogClosed() override;

    void submit();

    SubmitCallback onSubmit_;
    ClosedCallback onClosed_;
    UiLang uiLang_ = UiLang::En;
    int roleIdx_ = 0; // 0=VLM, 1=TranslatorOnly
    bool dedicatedMt_ = false;
    std::wstring errorText_;

    HWND edName_ = nullptr;
    HWND edModelPath_ = nullptr;
    HWND edMmprojPath_ = nullptr;

    ui::LabeledField fName_{};
    ui::LabeledField fModelPath_{};
    ui::LabeledField fMmprojPath_{};
    RectF rEdName_{};
    RectF rEdModelPath_{};
    RectF rEdMmprojPath_{};
};

// Real native Win32 modal popup for Confirming Model Deletion
class ConfirmDeleteDialog : public NativeModalDialogBase {
public:
    using ConfirmCallback = std::function<bool(bool deleteFilesOnDisk, std::string& outError)>;
    using ClosedCallback = std::function<void()>;

    bool show(HINSTANCE hInst,
              HWND owner,
              bool dark,
              const InstalledModel& model,
              ConfirmCallback onConfirm,
              ClosedCallback onClosed = nullptr,
              UiLang uiLang = UiLang::En);

private:
    void onCreateControls() override;
    void onDestroyControls() override;
    void onComputeLayout() override;
    void onPositionEdits() override;
    void onRender(const ui::UiPainter& p) override;
    void onClickTarget(const ClickTarget& ct) override;
    void onDialogClosed() override;

    InstalledModel model_;
    ConfirmCallback onConfirm_;
    ClosedCallback onClosed_;
    UiLang uiLang_ = UiLang::En;
    std::wstring errorText_;
};

} // namespace hoverdict
