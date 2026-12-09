#include "Core/SubSettings/GamePadSubSetting.hpp"
#include "Core/Settings.hpp"
#include "GameManager/PadRemote.hpp"

#include <imgui.h>
#include <qrcodegen/qrcodegen.hpp>

#include <algorithm>
#include <cmath>
#include <string>

namespace SplatPortEngine::Runtime::Detail {

std::string_view GamePadSubSetting::Title() const {
    return "GamePad";
}

int GamePadSubSetting::SortOrder() const {
    return 50;
}

Renderer::Ui::SubSettingAction GamePadSubSetting::Draw(const Renderer::Ui::SubSettingContext& Context) {
    const SplatModUi* Ui = Context.ModUi;
    if (!Ui) return Renderer::Ui::SubSettingAction::Stay;

    auto V = Settings::Get();
    bool Dirty = false;

    Ui->separator_text(Ui->user, "GamePad Screen & Audio");
    Dirty |= Ui->checkbox(Ui->user, "Separate GamePad window", &V.GamepadWindow);
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("The GamePad screen in its own window (move it to a second screen). Tab: the mouse aims "
                          "or touches the GamePad window.");
    }
    Dirty |= Ui->checkbox(Ui->user, "Play GamePad audio on PC", &V.GamepadAudioPc);
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Mixes the GamePad speaker into the PC audio when not streaming to a phone.");
    }
    Dirty |= Ui->checkbox(Ui->user, "GamePad on phone", &V.PhoneGamepad);
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("The GamePad screen on a phone or tablet on the same Wi-Fi, with touch. Open the address "
                          "below in its browser; nothing to install.");
    }

    if (V.PhoneGamepad) {
        const auto Urls = GameManager::PadRemote::Urls();
        for (size_t I = 0; I < Urls.size() && I < 3u; ++I) {
            ImGui::Bullet();
            ImGui::SameLine();
            ImGui::TextUnformatted(Urls[I].c_str());
        }

        static std::string QrText;
        static qrcodegen::QrCode Qr = qrcodegen::QrCode::encodeText("", qrcodegen::QrCode::Ecc::LOW);
        if (!Urls.empty()) {
            if (Urls[0] != QrText) {
                QrText = Urls[0];
                Qr = qrcodegen::QrCode::encodeText(QrText.c_str(), qrcodegen::QrCode::Ecc::MEDIUM);
            }
            const int Modules = Qr.getSize() + 8;
            const float Cell = std::max(2.0f, std::floor(180.0f / static_cast<float>(Modules)));
            const ImVec2 At = ImGui::GetCursorScreenPos();
            ImDrawList* DrawList = ImGui::GetWindowDrawList();
            DrawList->AddRectFilled(At, ImVec2(At.x + Cell * Modules, At.y + Cell * Modules),
                                    IM_COL32(255, 255, 255, 255));
            for (int Y = 0; Y < Qr.getSize(); ++Y) {
                for (int X = 0; X < Qr.getSize(); ++X) {
                    if (Qr.getModule(X, Y)) {
                        const ImVec2 A(At.x + Cell * (X + 4), At.y + Cell * (Y + 4));
                        DrawList->AddRectFilled(A, ImVec2(A.x + Cell, A.y + Cell), IM_COL32(0, 0, 0, 255));
                    }
                }
            }
            ImGui::Dummy(ImVec2(Cell * Modules, Cell * Modules));
        }

        const std::string Status = GameManager::PadRemote::Status();
        if (!Status.empty()) Ui->text_wrapped(Ui->user, Status.c_str());
    }

    if (Dirty) Settings::Set(V);
    return Renderer::Ui::SubSettingAction::Stay;
}

} // namespace SplatPortEngine::Runtime::Detail
