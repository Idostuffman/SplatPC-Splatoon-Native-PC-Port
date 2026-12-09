#include "Gx2/RenderApi.hpp"
#include "Gx2/AsyncContext.hpp"
#include "Gx2/FrameInterp.hpp"
#include "Gx2/Perf.hpp"
#include "HostBridge.hpp"
#include "Backends/Vulkan/Gx2/RenderInternal.hpp"
#include "Backends/Vulkan/VkHazardTracker.hpp"
#include "Backends/Vulkan/VkDebugDiag.hpp"
#include "Backends/Vulkan/VkDevice.hpp"
#include "Backends/Vulkan/VkInternal.hpp"
#include "Backends/Vulkan/VkImages.hpp"
#include "Backends/Vulkan/VkShader.hpp"
#include "Backends/Vulkan/VkSwapchain.hpp"
#include "Backends/Vulkan/VkSync.hpp"

#include <array>
#include <atomic>
#include <vector>

namespace SplatPortEngine::Renderer::Backends::Gx2::PresentDetail {
extern ::SplatPortEngine::Renderer::Vulkan::Image PresentRaw;
void CopyScanImage(::SplatPortEngine::Renderer::Vulkan::Image& Source,
                   ::SplatPortEngine::Renderer::Vulkan::Image& Target);
void SavePhotoPpm(const std::vector<uint8_t>& Rgba, uint32_t W, uint32_t H);
void RegisterInterpHooks();
void DestroyInterpImages();
} // namespace SplatPortEngine::Renderer::Backends::Gx2::PresentDetail

namespace SplatPortEngine::Renderer::Backends::Gx2 {

namespace PresentStateDetail {
struct EncodedScan {
    ::SplatPortEngine::Renderer::Vulkan::Image Srgb{};
    uint32_t Width{0};
    uint32_t Height{0};
};
EncodedScan Encoded[2]{};
::SplatPortEngine::Renderer::Vulkan::Image ScanCopy[2]{};
std::atomic<bool> PhotoRequest{false};

PadWindowSink PadSink{nullptr};
struct PadReadback {
    ::SplatPortEngine::Renderer::Vulkan::Buffer Buffer{};
    uint64_t Serial{0};
    uint32_t Width{0};
    uint32_t Height{0};
};
std::array<PadReadback, 3> PadReadbacks{};
unsigned PadNext{0};

void PadDeliver() {
    const uint64_t Done = ::SplatPortEngine::Renderer::Vulkan::GetKnownCompletedSerial();
    PadReadback* Newest = nullptr;
    for (auto& R : PadReadbacks) {
        if (R.Serial && R.Serial <= Done && (!Newest || R.Serial > Newest->Serial)) Newest = &R;
    }
    if (!Newest) return;
    if (PadSink && ::SplatPortEngine::Renderer::Vulkan::InvalidateMappedMemory(Newest->Buffer.Memory)) {
        PadSink(Newest->Buffer.Memory.Mapped, Newest->Width, Newest->Height);
    }
    const uint64_t Delivered = Newest->Serial;
    for (auto& R : PadReadbacks) {
        if (R.Serial && R.Serial <= Delivered) R.Serial = 0;
    }
}

void PadCapture(::SplatPortEngine::Renderer::Vulkan::Image& Source, uint32_t Width, uint32_t Height) {
    auto& R = PadReadbacks[PadNext];
    if (R.Serial || !Source.Handle || !Width || !Height) return;
    const VkDeviceSize Bytes = VkDeviceSize(Width) * Height * 4;
    if (!R.Buffer.Handle || R.Buffer.Size < Bytes) {
        ::SplatPortEngine::Renderer::Vulkan::DestroyBuffer(R.Buffer);
        R.Buffer = ::SplatPortEngine::Renderer::Vulkan::CreateBuffer(
            Bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, ::SplatPortEngine::Renderer::Vulkan::MemoryUse::Readback);
        if (!R.Buffer.Handle || !R.Buffer.Memory.Mapped) return;
    }
    VkCommandBuffer Cb = ::SplatPortEngine::Renderer::Vulkan::GetCommandBuffer();
    ::SplatPortEngine::Renderer::Vulkan::SyncImageForRead(Source, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                                                          VK_ACCESS_2_TRANSFER_READ_BIT);
    ::SplatPortEngine::Renderer::Vulkan::BarrierIfDirty();
    VkBufferImageCopy Region{};
    Region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    Region.imageExtent = {Width, Height, 1};
    vkCmdCopyImageToBuffer(Cb, Source.Handle, VK_IMAGE_LAYOUT_GENERAL, R.Buffer.Handle, 1, &Region);
    VkMemoryBarrier2 Host{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    Host.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    Host.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    Host.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    Host.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo Dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    Dependency.memoryBarrierCount = 1;
    Dependency.pMemoryBarriers = &Host;
    vkCmdPipelineBarrier2(Cb, &Dependency);
    R.Serial = ::SplatPortEngine::Renderer::Vulkan::GetRecordingSerial();
    R.Width = Width;
    R.Height = Height;
    PadNext = (PadNext + 1u) % PadReadbacks.size();
}
} // namespace PresentStateDetail

void SetPadWindowSink(PadWindowSink Sink) {
    PresentStateDetail::PadSink = Sink;
    if (!Sink) {
        for (auto& R : PresentStateDetail::PadReadbacks) {
            ::SplatPortEngine::Renderer::Vulkan::DestroyBuffer(R.Buffer);
            R = {};
        }
        PresentStateDetail::PadNext = 0;
    }
}

void Internal::ShutdownScanImages() {
    SetPadWindowSink(nullptr);
    for (auto& E : PresentStateDetail::Encoded) {
        ::SplatPortEngine::Renderer::Vulkan::DestroyImage(E.Srgb);
        E = {};
    }
    for (auto& C : PresentStateDetail::ScanCopy) ::SplatPortEngine::Renderer::Vulkan::DestroyImage(C);
    PresentDetail::DestroyInterpImages();
}

void RequestPhoto() {
    PresentStateDetail::PhotoRequest.store(true, std::memory_order_relaxed);
}
uint32_t GetScanDrcSourceId() {
    return Internal::State().ScanDrcSourceId;
}
uint64_t GetCompletedSerial() {
    return ::SplatPortEngine::Renderer::Vulkan::GetKnownCompletedSerial();
}
void SetScanFormat(bool Gamepad, uint32_t Format) {
    Internal::State().ScanFormats[Gamepad ? 1u : 0u] = Format;
}

void CopyToScanBuffer(uint32_t CbAddr, uint32_t ScanTarget, uint8_t* Mem, const uint8_t* Descriptor) {
    auto& S = Internal::State();
    const ColorImageKey ScanKey = Internal::BuildColorImageKey(CbAddr, Mem, Descriptor);
    auto It = S.CbMap.find(ScanKey);
    if (It == S.CbMap.end() && ScanKey[7] <= 1u) {
        for (auto Cand = S.CbMap.begin(); Cand != S.CbMap.end(); ++Cand) {
            ColorImageKey Key = Cand->first;
            if (Key[7] > 1u) continue;
            Key[7] = ScanKey[7];
            if (Key == ScanKey) {
                It = Cand;
                break;
            }
        }
    }
    if (It == S.CbMap.end()) return;
    ColorTarget& Scan = It->second;
    Internal::FlushPendingColorClear(Scan);
    const unsigned Pad = (ScanTarget != 0u && ScanTarget != 1u) ? 1u : 0u;
    if (!Pad)
        S.ScanTvSourceId = Scan.Id;
    else
        S.ScanDrcSourceId = Scan.Id;
    ::SplatPortEngine::Renderer::Vulkan::DebugDiag::NoteScanCopy(Pad != 0u, CbAddr, Scan.Id, Scan.Width, Scan.Height,
                                                                 Scan.Gx2Format);

    ::SplatPortEngine::Renderer::Vulkan::Image* Img = &Scan.Img;
    if (S.ScanFormats[Pad] & 0x400u) {
        auto& Enc = PresentStateDetail::Encoded[Pad];
        if (!Enc.Srgb.Handle || Enc.Width != Scan.Img.Desc.Width || Enc.Height != Scan.Img.Desc.Height) {
            ::SplatPortEngine::Renderer::Vulkan::DestroyImage(Enc.Srgb);
            ::SplatPortEngine::Renderer::Vulkan::ImageDesc Desc{};
            Desc.Width = Scan.Img.Desc.Width;
            Desc.Height = Scan.Img.Desc.Height;
            Desc.Usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            Desc.Flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            Desc.Format = VK_FORMAT_R8G8B8A8_SRGB;
            ::SplatPortEngine::Renderer::Vulkan::CreateImage(Enc.Srgb, Desc);
            Enc.Width = Scan.Img.Desc.Width;
            Enc.Height = Scan.Img.Desc.Height;
        }
        Internal::EndRendering();
        ::SplatPortEngine::Renderer::Vulkan::SyncImageForRead(Scan.Img, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                                                              VK_ACCESS_2_TRANSFER_READ_BIT);
        ::SplatPortEngine::Renderer::Vulkan::SyncImageForWrite(Enc.Srgb, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                                                               VK_ACCESS_2_TRANSFER_WRITE_BIT, true);
        VkImageBlit Blit{};
        Blit.srcSubresource = Blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        Blit.srcOffsets[1] = Blit.dstOffsets[1] = {int32_t(Enc.Width), int32_t(Enc.Height), 1};
        vkCmdBlitImage(::SplatPortEngine::Renderer::Vulkan::GetCommandBuffer(), Scan.Img.Handle,
                       VK_IMAGE_LAYOUT_GENERAL, Enc.Srgb.Handle, VK_IMAGE_LAYOUT_GENERAL, 1, &Blit, VK_FILTER_LINEAR);
        ::SplatPortEngine::Renderer::Vulkan::NoteImageWriteStage(Enc.Srgb, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                                                                 VK_ACCESS_2_TRANSFER_WRITE_BIT);
        Img = &Enc.Srgb;
    } else if (Scan.Img.Handle) {
        Internal::EndRendering();
        PresentDetail::CopyScanImage(Scan.Img, PresentStateDetail::ScanCopy[Pad]);
        if (PresentStateDetail::ScanCopy[Pad].Handle) Img = &PresentStateDetail::ScanCopy[Pad];
    }
    S.ScanImage[Pad] = Img;
    S.ScanW[Pad] = Scan.Img.Desc.Width;
    S.ScanH[Pad] = Scan.Img.Desc.Height;
}

void PresentFrame(void* SdlWindow, bool GamepadMode) {
    (void)SdlWindow;
    FrameInterp::BeginPresent();
    PresentDetail::RegisterInterpHooks();
    PerfScope Scope(PerfSlot::Present);
    if (!::SplatPortEngine::Renderer::Vulkan::IsDeviceReady()) return;
    Internal::EndRendering();

    auto& S = Internal::State();
    const unsigned Idx = GamepadMode ? 1u : 0u;
    ::SplatPortEngine::Renderer::Vulkan::Image* Img = S.ScanImage[Idx];
    const uint32_t W = S.ScanW[Idx], H = S.ScanH[Idx];
    ::SplatPortEngine::Renderer::Vulkan::Image* Source = Img;
    if (Img && Img->Handle && Img->Desc.Format == VK_FORMAT_R8G8B8A8_SRGB &&
        !::SplatPortEngine::Renderer::Vulkan::Detail::CanPresentDraw(*Img)) {
        PresentDetail::CopyScanImage(*Img, PresentDetail::PresentRaw);
        Source = &PresentDetail::PresentRaw;
    }
    const auto& Host = GetHostCallbacks();
    if (Host.QueryModCapture && Host.SubmitModCapture) {
        uint32_t View = 0, Cw = 0, Ch = 0;
        if (Host.QueryModCapture(&View, &Cw, &Ch, Host.User)) {
            ::SplatPortEngine::Renderer::Vulkan::Image* Cap =
                (View == 1u) ? S.ScanImage[1] : ((!GamepadMode && Source && Source->Handle) ? Source : S.ScanImage[0]);
            std::vector<uint8_t> Pixels;
            if (Cap && Cap->Handle &&
                ::SplatPortEngine::Renderer::Vulkan::ReadImageSubresource(*Cap, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0,
                                                                          Cap->Desc.Width, Cap->Desc.Height, Pixels)) {
                Host.SubmitModCapture(Pixels.data(), Cap->Desc.Width, Cap->Desc.Height, Host.User);
            }
        }
    }
    const bool Held = ::SplatPortEngine::Renderer::Vulkan::HasSwapchainSurface() && FrameInterp::OnFrameComplete(Idx);
    if (PresentStateDetail::PadSink) {
        PresentStateDetail::PadDeliver();
        ::SplatPortEngine::Renderer::Vulkan::Image* Pad = S.ScanImage[1];
        if (!Held && Pad && Pad->Handle &&
            (Pad->Desc.Format == VK_FORMAT_R8G8B8A8_UNORM || Pad->Desc.Format == VK_FORMAT_R8G8B8A8_SRGB)) {
            PresentStateDetail::PadCapture(*Pad, S.ScanW[1], S.ScanH[1]);
        }
    }
    if (Held) return;
    if (::SplatPortEngine::Renderer::Vulkan::HasSwapchainSurface()) {
        static ::SplatPortEngine::Renderer::Vulkan::Image Empty{};
        const bool Photo = PresentStateDetail::PhotoRequest.exchange(false, std::memory_order_relaxed);
        if (Photo) ::SplatPortEngine::Renderer::Vulkan::SetCapturePresents(true);
        const bool Ok =
            ::SplatPortEngine::Renderer::Vulkan::PresentImage((Source && Source->Handle) ? *Source : Empty, W, H);
        if (Photo) {
            ::SplatPortEngine::Renderer::Vulkan::SetCapturePresents(false);
            std::vector<uint8_t> Rgba;
            uint32_t Pw = 0, Ph = 0;
            if (Ok && ::SplatPortEngine::Renderer::Vulkan::GetLastPresent(Rgba, Pw, Ph))
                PresentDetail::SavePhotoPpm(Rgba, Pw, Ph);
        }
    } else {
        ::SplatPortEngine::Renderer::Vulkan::SubmitCommands(false);
    }
    Internal::WarmPoll();
    QueryPoll();
    Internal::WarmPoll();
    ::SplatPortEngine::Renderer::Vulkan::DebugDiag::NoteFramePresent(
        Internal::Counters().Draws, ::SplatPortEngine::Renderer::Vulkan::GetValidationErrorCount(),
        ::SplatPortEngine::Renderer::Vulkan::GetValidationWarningCount());
}

void StartSplashWarmup() {
    class SplashWork final : public AsyncWork {
    public:
        void Run() override {
            Internal::PresentSplash(0.0);
            StartupWarmup(Internal::PresentSplash);
            Internal::PresentSplash(1.0);
            Internal::DestroySplash();
        }
    };
    PostAsyncWork(std::make_unique<SplashWork>());
}

} // namespace SplatPortEngine::Renderer::Backends::Gx2
