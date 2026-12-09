#include "Cafe/SndCore/SndCoreDetail.hpp"
#include "Core/Dispatch.hpp"
#include "Core/MemoryAccess.hpp"
#include "Core/Settings.hpp"

#include <algorithm>
#include <atomic>
#include <stdexcept>

namespace SplatPortEngine::Runtime::Cafe::SndCoreDetail {

namespace {
std::atomic<void (*)(const float*, uint32_t)> PadSink{nullptr};
float PadFrame[AxFrameSamples * 2u]{};
} // namespace

void DeliverPadAudioFrame() {
    if (auto Sink = PadSink.load()) Sink(PadFrame, AxFrameSamples);
}

void RunAuxCallbacks() {
    uint8_t* Mem = GuestMemory();
    CPUState& Cpu = CallbackCpu();
    auto& OutBuf = DeviceOutput();
    auto& InBuf = AuxInput();
    auto& PrevBuf = AuxPrevious();
    const uint32_t Pointers = AudioStorage() + 0x9000u;
    const uint32_t Info = Pointers + 0x20u;
    const uint32_t Samples = Pointers + 0x40u;

    for (unsigned Device = 0; Device < 3u; ++Device) {
        const unsigned Count = Device == 0u ? 1u : Device == 1u ? 2u : 4u;
        const unsigned Channels = Device == 0u ? 6u : Device == 1u ? 4u : 1u;
        for (unsigned Id = 0; Id < Count; ++Id) {
            for (unsigned Bus = 0; Bus < 3u; ++Bus) {
                AuxState State;
                {
                    std::lock_guard Lock(CallbackMutex());
                    State = AuxStates()[Device][Id][Bus];
                }
                for (unsigned C = 0; C < Channels; ++C) {
                    for (unsigned N = 0; N < AxFrameSamples; ++N) {
                        if (State.Callback) {
                            OutBuf[Device][Id][C][N] += PrevBuf[Device][Id][Bus][C][N] * State.Volume;
                        } else {
                            PrevBuf[Device][Id][Bus][C][N] = 0.0f;
                        }
                    }
                }
                if (!State.Callback) continue;

                Write32(Mem, Info, Channels);
                Write32(Mem, Info + 4u, AxFrameSamples);
                for (unsigned C = 0; C < Channels; ++C) {
                    Write32(Mem, Pointers + C * 4u, Samples + C * AxFrameSamples * 4u);
                    for (unsigned N = 0; N < AxFrameSamples; ++N) {
                        Write32(Mem, Samples + (C * AxFrameSamples + N) * 4u,
                                static_cast<uint32_t>(MixPcm(InBuf[Device][Id][Bus][C][N])));
                    }
                }
                Cpu.r[3] = Pointers;
                Cpu.r[4] = State.Context;
                Cpu.r[5] = Info;
                Cpu.lr = 0u;
                Dispatch(&Cpu, State.Callback);

                for (unsigned C = 0; C < Channels; ++C) {
                    for (unsigned N = 0; N < AxFrameSamples; ++N) {
                        PrevBuf[Device][Id][Bus][C][N] = static_cast<float>(static_cast<int32_t>(
                                                             Read32(Mem, Samples + (C * AxFrameSamples + N) * 4u))) /
                                                         32768.0f;
                    }
                }
            }
        }
    }
}

void RunFinalMixCallbacks(float* Output) {
    uint8_t* Mem = GuestMemory();
    CPUState& Cpu = CallbackCpu();
    auto& OutBuf = DeviceOutput();
    const bool MixPad = Settings::GGamepadAudioPc.load(std::memory_order_relaxed) && !PadSink.load();
    const bool WantPad = MixPad || PadSink.load() != nullptr;
    std::fill_n(PadFrame, AxFrameSamples * 2u, 0.0f);

    for (unsigned Device = 0; Device < 2u; ++Device) {
        uint32_t Callback = 0;
        {
            std::lock_guard Lock(CallbackMutex());
            Callback = FinalCallbacks()[Device];
        }
        if (!Callback) {
            if (Device == 0u) {
                for (unsigned N = 0; N < AxFrameSamples; ++N) {
                    for (unsigned C = 0; C < 2u; ++C) {
                        Output[N * 2u + C] =
                            std::clamp(static_cast<float>(MixPcm(OutBuf[0][0][C][N])) / 32768.0f, -1.0f, 1.0f);
                    }
                }
            } else if (WantPad) {
                for (unsigned N = 0; N < AxFrameSamples; ++N) {
                    for (unsigned C = 0; C < 2u; ++C) {
                        PadFrame[N * 2u + C] =
                            std::clamp(static_cast<float>(MixPcm(OutBuf[1][0][C][N])) / 32768.0f, -1.0f, 1.0f);
                    }
                }
            }
            continue;
        }

        const uint32_t Info = AudioStorage() + 0x1000u + Device * 0x2000u;
        const unsigned Channels = Device ? 4u : 6u;
        const unsigned Devices = Device ? 2u : 1u;
        const uint32_t Pointers = Info + 0x10u;
        const uint32_t Samples = Info + 0x40u;

        Write32(Mem, Info, Pointers);
        Write16(Mem, Info + 4u, static_cast<uint16_t>(Channels));
        Write16(Mem, Info + 6u, AxFrameSamples);
        Write16(Mem, Info + 8u, static_cast<uint16_t>(Devices));
        Write16(Mem, Info + 10u, static_cast<uint16_t>(Channels));

        for (unsigned C = 0; C < Channels * Devices; ++C) {
            const uint32_t Buffer = Samples + C * AxFrameSamples * 4u;
            Write32(Mem, Pointers + C * 4u, Buffer);
            for (unsigned N = 0; N < AxFrameSamples; ++N) {
                const float Sample = OutBuf[Device][C / Channels][C % Channels][N];
                Write32(Mem, Buffer + N * 4u, static_cast<uint32_t>(MixPcm(Sample)));
            }
        }

        Cpu.r[3] = Info;
        Cpu.lr = 0u;
        Dispatch(&Cpu, Callback);

        if (Device == 1u && WantPad) {
            // DRC 0 comes first in the buffer array: channels 0/1 are its left/right.
            const unsigned Count = (std::min)(unsigned(Read16(Mem, Info + 10u)), Channels);
            for (unsigned N = 0; N < AxFrameSamples; ++N) {
                for (unsigned C = 0; C < 2u; ++C) {
                    const unsigned Source = Count == 1u ? 0u : C;
                    const int32_t Pcm =
                        Source < Count ? static_cast<int32_t>(Read32(Mem, Samples + (Source * AxFrameSamples + N) * 4u))
                                       : 0;
                    PadFrame[N * 2u + C] = std::clamp(static_cast<float>(Pcm) / 32768.0f, -1.0f, 1.0f);
                }
            }
        }
        if (Device == 0u) {
            const unsigned Count = Read16(Mem, Info + 10u);
            if (Count > Channels) throw std::runtime_error("AX final mix output channel count exceeds input channels");
            for (unsigned N = 0; N < AxFrameSamples; ++N) {
                for (unsigned C = 0; C < 2u; ++C) {
                    const unsigned Source = Count == 1u ? 0u : C;
                    const int32_t Pcm =
                        Source < Count ? static_cast<int32_t>(Read32(Mem, Samples + (Source * AxFrameSamples + N) * 4u))
                                       : 0;
                    Output[N * 2u + C] = std::clamp(static_cast<float>(Pcm) / 32768.0f, -1.0f, 1.0f);
                }
            }
        }
    }
    if (MixPad) {
        for (unsigned I = 0; I < AxFrameSamples * 2u; ++I) {
            Output[I] = std::clamp(Output[I] + PadFrame[I], -1.0f, 1.0f);
        }
    }
}

} // namespace SplatPortEngine::Runtime::Cafe::SndCoreDetail

namespace SplatPortEngine::Runtime::Cafe {

void SndCoreSetPadSink(void (*Sink)(const float*, uint32_t)) {
    SndCoreDetail::PadSink.store(Sink);
}

} // namespace SplatPortEngine::Runtime::Cafe
