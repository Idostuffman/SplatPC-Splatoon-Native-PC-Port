// PadRemote.cpp — see PadRemote.hpp. Windows only (Winsock, WIC for JPEG, BCrypt for SHA-1 and the
// token): no external library required. Other systems get stubs.
#include "GameManager/PadRemote.hpp"

#include "Core/ScreenMode.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <bcrypt.h>
#include <wincodec.h>

#include "Cafe/SndCore.hpp"
#include "Utils.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <thread>

namespace SplatPortEngine::Runtime::GameManager::PadRemote {
namespace {

constexpr uint32_t PadW = 854u;
constexpr uint32_t PadH = 480u;

// The page the phone opens (served at /?t=TOKEN). One touch at a time, like the real GamePad.
const char PageHtml[] = R"HTML(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1,user-scalable=no,viewport-fit=cover">
<meta name="mobile-web-app-capable" content="yes"><meta name="apple-mobile-web-app-capable" content="yes">
<meta name="theme-color" content="#000"><title>Splatoon GamePad</title>
<style>html,body{margin:0;height:100%;background:#000;overflow:hidden;overscroll-behavior:none;touch-action:none;
-webkit-user-select:none;user-select:none;-webkit-touch-callout:none}
#v{position:fixed;inset:0;width:100%;height:100%;object-fit:contain;touch-action:none;-webkit-user-drag:none}
#s{position:fixed;left:10px;top:10px;color:#ddd;font:15px sans-serif;pointer-events:none;text-shadow:0 0 3px #000}</style>
</head><body><img id="v" alt="" draggable="false"><div id="s">Connecting...</div><script>
const t=new URLSearchParams(location.search).get('t')||'';
const v=document.getElementById('v'),s=document.getElementById('s');
let ws=null,shown=null,down=null,lock=null,ac=null,next=0;
// GamePad sound: int16 stereo, 32 kHz, small jitter buffer (starts 0.06 s ahead, drops past 0.2 s).
function sound(){try{if(!ac){const C=window.AudioContext||window.webkitAudioContext;if(C)ac=new C({latencyHint:'interactive'});}
 if(ac&&ac.state!=='running')ac.resume().then(()=>{if(ac.state==='running'&&s.textContent==='Tap the screen for sound')s.textContent='';});}catch(_){}}
function play(buf){
 if(!ac||ac.state!=='running')return;
 const n=(buf.byteLength-1)>>2;if(n<1)return;
 const d=new DataView(buf,1),b=ac.createBuffer(2,n,32000),l=b.getChannelData(0),r=b.getChannelData(1);
 for(let i=0;i<n;i++){l[i]=d.getInt16(i*4,true)/32768;r[i]=d.getInt16(i*4+2,true)/32768;}
 const now=ac.currentTime;
 if(next<now+0.01)next=now+0.06;
 if(next>now+0.2)return;
 const src=ac.createBufferSource();src.buffer=b;src.connect(ac.destination);src.start(next);next+=n/32000;}
function ack(){if(ws&&ws.readyState===1)ws.send('a');}
function connect(){
 ws=new WebSocket('ws://'+location.host+'/ws?t='+encodeURIComponent(t));ws.binaryType='arraybuffer';
 ws.onopen=()=>{s.textContent=ac&&ac.state==='running'?'':'Tap the screen for sound';};
 ws.onmessage=e=>{
  if(typeof e.data==='string'){s.textContent=e.data;return;}
  if(new Uint8Array(e.data,0,1)[0]===1){play(e.data);return;}
  const u=URL.createObjectURL(new Blob([e.data],{type:'image/jpeg'}));
  v.onload=()=>{if(shown)URL.revokeObjectURL(shown);shown=u;ack();};
  v.onerror=()=>{URL.revokeObjectURL(u);ack();};
  v.src=u;};
 ws.onclose=()=>{if(!s.textContent||s.textContent==='')s.textContent='Reconnecting...';down=null;setTimeout(connect,1000);};
}
function pos(e){
 const r=v.getBoundingClientRect(),k=Math.min(r.width/854,r.height/480),w=854*k,h=480*k;
 const x=(e.clientX-r.left-(r.width-w)/2)/w,y=(e.clientY-r.top-(r.height-h)/2)/h;
 return [x,y];}
function send(m){if(ws&&ws.readyState===1)ws.send(m);}
function xy(p){return Math.round(Math.min(Math.max(p[0],0),1)*853)+' '+Math.round(Math.min(Math.max(p[1],0),1)*479);}
async function awake(){try{if('wakeLock' in navigator&&!lock){lock=await navigator.wakeLock.request('screen');lock.onrelease=()=>{lock=null};}}catch(_){}}
function full(){const d=document.documentElement;
 if(!document.fullscreenElement&&d.requestFullscreen)d.requestFullscreen({navigationUI:'hide'}).then(()=>{
  if(screen.orientation&&screen.orientation.lock)screen.orientation.lock('landscape').catch(()=>{});}).catch(()=>{});}
v.addEventListener('pointerdown',e=>{e.preventDefault();sound();full();awake();
 if(down!==null)return;const p=pos(e);if(p[0]<0||p[0]>1||p[1]<0||p[1]>1)return;
 down=e.pointerId;send('d '+xy(p));});
v.addEventListener('pointermove',e=>{if(e.pointerId===down){e.preventDefault();send('m '+xy(pos(e)));}});
function up(e){sound();if(e.pointerId===down){down=null;send('u');}}
v.addEventListener('pointerup',up);v.addEventListener('pointercancel',up);
document.addEventListener('contextmenu',e=>e.preventDefault());
document.addEventListener('visibilitychange',()=>{if(document.hidden){if(down!==null){down=null;send('u');}}else awake();});
connect();
</script></body></html>)HTML";

std::mutex FrameLock;
std::condition_variable FrameCv;
std::vector<uint8_t> FrameRgba;
uint32_t FrameW = 0;
uint32_t FrameH = 0;
uint64_t FrameSeq = 0;
std::atomic<bool> WantFrame{false};
std::atomic<bool> HasClient{false};

std::atomic<bool> StopFlag{false};
std::thread& ServerThread = *new std::thread(); // never destroyed: avoids std::terminate at exit
SOCKET ListenSocket = INVALID_SOCKET;
int ActivePort = 0;
std::string AuthToken;
std::mutex InfoLock;
std::string LastError;
std::string PeerIp;
std::vector<std::string> CachedUrls;
std::chrono::steady_clock::time_point CachedUrlsTime;

struct Session {
    SOCKET Sock{INVALID_SOCKET};
    std::atomic<bool> Closed{false};
    std::atomic<bool> Acked{true};
    std::mutex SendLock;
    std::thread Sender;
    std::thread Receiver;
    std::thread Audio;
};

std::mutex AudioLock;
std::vector<int16_t> AudioRing;
void AudioSink(const float* Stereo, uint32_t Frames) {
    std::lock_guard Lock(AudioLock);
    for (uint32_t I = 0; I < Frames * 2u; ++I) {
        AudioRing.push_back(static_cast<int16_t>(std::clamp(Stereo[I], -1.0f, 1.0f) * 32767.0f));
    }
    constexpr size_t MaxSamples = 32000u * 2u * 2u / 10u;
    if (AudioRing.size() > MaxSamples) {
        AudioRing.erase(AudioRing.begin(), AudioRing.end() - static_cast<std::ptrdiff_t>(MaxSamples));
    }
}

Session* ActiveSession = nullptr; // server thread only

void SetInfo(const std::string& Error, const std::string& Peer) {
    std::lock_guard Lock(InfoLock);
    LastError = Error;
    PeerIp = Peer;
}

std::string Base64Encode(const uint8_t* Data, size_t Size) {
    static constexpr char Chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string Out;
    for (size_t I = 0; I < Size; I += 3u) {
        const uint32_t N = (uint32_t(Data[I]) << 16) | (I + 1u < Size ? uint32_t(Data[I + 1u]) << 8 : 0u) |
                           (I + 2u < Size ? uint32_t(Data[I + 2u]) : 0u);
        Out += Chars[(N >> 18) & 63u];
        Out += Chars[(N >> 12) & 63u];
        Out += I + 1u < Size ? Chars[(N >> 6) & 63u] : '=';
        Out += I + 2u < Size ? Chars[N & 63u] : '=';
    }
    return Out;
}

bool ComputeSha1(const std::string& Text, uint8_t Out[20]) {
    BCRYPT_ALG_HANDLE Alg = nullptr;
    BCRYPT_HASH_HANDLE Hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&Alg, BCRYPT_SHA1_ALGORITHM, nullptr, 0) != 0) return false;
    const bool Ok =
        BCryptCreateHash(Alg, &Hash, nullptr, 0, nullptr, 0, 0) == 0 &&
        BCryptHashData(Hash, reinterpret_cast<PUCHAR>(const_cast<char*>(Text.data())), ULONG(Text.size()), 0) == 0 &&
        BCryptFinishHash(Hash, Out, 20, 0) == 0;
    if (Hash) BCryptDestroyHash(Hash);
    BCryptCloseAlgorithmProvider(Alg, 0);
    return Ok;
}

std::string RandomToken() {
    uint8_t Bytes[8]{};
    BCryptGenRandom(nullptr, Bytes, sizeof(Bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    static constexpr char Hex[] = "0123456789abcdef";
    std::string Out;
    for (uint8_t B : Bytes) {
        Out += Hex[B >> 4];
        Out += Hex[B & 15u];
    }
    return Out;
}

bool IsPrivatePeer(const sockaddr_in& Addr) {
    const uint32_t Ip = ntohl(Addr.sin_addr.s_addr);
    return (Ip >> 24) == 127u || (Ip >> 24) == 10u || (Ip >> 20) == 0xAC1u || (Ip >> 16) == 0xC0A8u ||
           (Ip >> 16) == 0xA9FEu;
}

std::string IpToText(const in_addr& Addr) {
    char Text[INET_ADDRSTRLEN]{};
    inet_ntop(AF_INET, &Addr, Text, sizeof(Text));
    return Text;
}

bool SendAll(SOCKET Sock, const void* Data, size_t Size) {
    const char* Ptr = static_cast<const char*>(Data);
    while (Size) {
        const int Sent = ::send(Sock, Ptr, static_cast<int>(std::min<size_t>(Size, 1u << 20)), 0);
        if (Sent <= 0) return false;
        Ptr += Sent;
        Size -= static_cast<size_t>(Sent);
    }
    return true;
}

bool RecvAll(SOCKET Sock, void* Data, size_t Size) {
    char* Ptr = static_cast<char*>(Data);
    while (Size) {
        const int Got = ::recv(Sock, Ptr, static_cast<int>(Size), 0);
        if (Got <= 0) return false;
        Ptr += Got;
        Size -= static_cast<size_t>(Got);
    }
    return true;
}

bool WsSend(Session& S, uint8_t Opcode, const void* Data, size_t Size) {
    uint8_t Head[10]{};
    size_t HeadSize = 2u;
    Head[0] = static_cast<uint8_t>(0x80u | Opcode);
    if (Size < 126u) {
        Head[1] = static_cast<uint8_t>(Size);
    } else if (Size < 65536u) {
        Head[1] = 126u;
        Head[2] = static_cast<uint8_t>(Size >> 8);
        Head[3] = static_cast<uint8_t>(Size);
        HeadSize = 4u;
    } else {
        Head[1] = 127u;
        for (int I = 0; I < 8; ++I) Head[2 + I] = static_cast<uint8_t>(uint64_t(Size) >> (56 - 8 * I));
        HeadSize = 10u;
    }
    std::lock_guard Lock(S.SendLock);
    return SendAll(S.Sock, Head, HeadSize) && SendAll(S.Sock, Data, Size);
}

struct JpegEncoder {
    IWICImagingFactory* Factory{nullptr};
    std::vector<uint8_t> Bgr;
    float Quality{0.7f};

    bool Init() {
        if (const std::string Q = Utils::GetEnv({"SPLATPORT_PHONE_JPEG_QUALITY", "RBREW_PHONE_JPEG_QUALITY"});
            !Q.empty()) {
            Quality = std::clamp(static_cast<float>(std::atof(Q.c_str())), 0.1f, 1.0f);
        }
        return SUCCEEDED(
            CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&Factory)));
    }

    ~JpegEncoder() {
        if (Factory) Factory->Release();
    }

    bool Encode(const uint8_t* Rgba, uint32_t W, uint32_t H, std::vector<uint8_t>& Out) {
        Bgr.resize(size_t(W) * H * 3u);
        for (size_t I = 0, J = 0, N = size_t(W) * H; I < N; ++I, J += 3u) {
            Bgr[J] = Rgba[I * 4u + 2u];
            Bgr[J + 1u] = Rgba[I * 4u + 1u];
            Bgr[J + 2u] = Rgba[I * 4u];
        }
        IStream* Stream = nullptr;
        IWICBitmapEncoder* Encoder = nullptr;
        IWICBitmapFrameEncode* Frame = nullptr;
        IPropertyBag2* Props = nullptr;
        bool Ok = SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &Stream)) &&
                  SUCCEEDED(Factory->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &Encoder)) &&
                  SUCCEEDED(Encoder->Initialize(Stream, WICBitmapEncoderNoCache)) &&
                  SUCCEEDED(Encoder->CreateNewFrame(&Frame, &Props));
        if (Ok) {
            PROPBAG2 Option{};
            Option.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
            VARIANT Value;
            VariantInit(&Value);
            Value.vt = VT_R4;
            Value.fltVal = Quality;
            Props->Write(1, &Option, &Value);
            WICPixelFormatGUID Format = GUID_WICPixelFormat24bppBGR;
            Ok = SUCCEEDED(Frame->Initialize(Props)) && SUCCEEDED(Frame->SetSize(W, H)) &&
                 SUCCEEDED(Frame->SetPixelFormat(&Format)) && IsEqualGUID(Format, GUID_WICPixelFormat24bppBGR) &&
                 SUCCEEDED(Frame->WritePixels(H, W * 3u, UINT(Bgr.size()), Bgr.data())) &&
                 SUCCEEDED(Frame->Commit()) && SUCCEEDED(Encoder->Commit());
        }
        if (Ok) {
            HGLOBAL Memory = nullptr;
            STATSTG Stat{};
            Ok = SUCCEEDED(GetHGlobalFromStream(Stream, &Memory)) && SUCCEEDED(Stream->Stat(&Stat, STATFLAG_NONAME));
            if (Ok) {
                const void* Bytes = GlobalLock(Memory);
                Out.assign(static_cast<const uint8_t*>(Bytes),
                           static_cast<const uint8_t*>(Bytes) + Stat.cbSize.LowPart);
                GlobalUnlock(Memory);
            }
        }
        if (Props) Props->Release();
        if (Frame) Frame->Release();
        if (Encoder) Encoder->Release();
        if (Stream) Stream->Release();
        return Ok;
    }
};

void SetPhoneTouch(bool Down, int X, int Y) {
    X = std::clamp(X, 0, static_cast<int>(PadW) - 1);
    Y = std::clamp(Y, 0, static_cast<int>(PadH) - 1);
    Runtime::PhoneTouch.store(Down ? (0x80000000u | (uint32_t(Y) << 16) | uint32_t(X)) : 0u,
                              std::memory_order_relaxed);
}

void SenderLoop(Session* S) {
    const bool Com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    {
        JpegEncoder Jpeg;
        if (!Jpeg.Init()) {
            Utils::TraceLog(Utils::LogLevel::Error, "phone", "JPEG encoder (WIC) unavailable");
            S->Closed = true;
        }
        int Fps = 30;
        if (const std::string F = Utils::GetEnv({"SPLATPORT_PHONE_FPS", "RBREW_PHONE_FPS"}); !F.empty()) {
            Fps = std::clamp(std::atoi(F.c_str()), 5, 60);
        }
        const auto Interval = std::chrono::microseconds(1000000 / Fps);
        auto Last = std::chrono::steady_clock::now() - Interval;
        uint64_t Seen = 0;
        std::vector<uint8_t> Rgba;
        std::vector<uint8_t> Out;
        uint32_t W = 0;
        uint32_t H = 0;
        unsigned Frames = 0;
        double EncodeMs = 0.0;
        size_t Bytes = 0;
        auto Report = std::chrono::steady_clock::now();
        while (!S->Closed) {
            for (int I = 0; I < 1000 && !S->Acked && !S->Closed; ++I) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            const auto Wake = Last + Interval;
            if (std::chrono::steady_clock::now() < Wake) std::this_thread::sleep_until(Wake);
            {
                std::unique_lock Lock(FrameLock);
                WantFrame = true;
                FrameCv.wait_for(Lock, std::chrono::milliseconds(500), [&] { return FrameSeq != Seen || S->Closed; });
                WantFrame = false;
                if (FrameSeq == Seen || S->Closed) continue;
                Seen = FrameSeq;
                Rgba.swap(FrameRgba);
                W = FrameW;
                H = FrameH;
            }
            Last = std::chrono::steady_clock::now();
            if (Rgba.size() < size_t(W) * H * 4u || !Jpeg.Encode(Rgba.data(), W, H, Out)) continue;
            EncodeMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - Last).count();
            S->Acked = false;
            if (!WsSend(*S, 2u, Out.data(), Out.size())) S->Closed = true;
            ++Frames;
            Bytes += Out.size();
            if (std::chrono::steady_clock::now() - Report > std::chrono::seconds(10)) {
                Utils::TraceLog(Utils::LogLevel::Info, "phone", "%.1f pictures/s, %zu KB each, encode %.1f ms",
                                Frames / 10.0, Frames ? Bytes / Frames / 1024u : 0u,
                                Frames ? EncodeMs / Frames : 0.0);
                Frames = 0;
                Bytes = 0;
                EncodeMs = 0.0;
                Report = std::chrono::steady_clock::now();
            }
        }
    }
    if (Com) CoUninitialize();
    shutdown(S->Sock, SD_BOTH);
}

void AudioLoop(Session* S) {
    std::vector<uint8_t> Out;
    std::vector<int16_t> Chunk;
    while (!S->Closed) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        {
            std::lock_guard Lock(AudioLock);
            Chunk.swap(AudioRing);
        }
        if (Chunk.empty()) continue;
        Out.resize(1u + Chunk.size() * 2u);
        Out[0] = 1u;
        for (size_t I = 0; I < Chunk.size(); ++I) {
            Out[1u + I * 2u] = static_cast<uint8_t>(uint16_t(Chunk[I]) & 255u);
            Out[2u + I * 2u] = static_cast<uint8_t>(uint16_t(Chunk[I]) >> 8);
        }
        Chunk.clear();
        if (!WsSend(*S, 2u, Out.data(), Out.size())) {
            S->Closed = true;
            shutdown(S->Sock, SD_BOTH);
        }
    }
}

void ReceiverLoop(Session* S) {
    std::vector<uint8_t> Payload;
    while (!S->Closed) {
        uint8_t Head[2]{};
        if (!RecvAll(S->Sock, Head, 2u)) break;
        const uint8_t Opcode = Head[0] & 15u;
        uint64_t Size = Head[1] & 127u;
        if (!(Head[1] & 0x80u)) break;
        if (Size == 126u) {
            uint8_t Ext[2]{};
            if (!RecvAll(S->Sock, Ext, 2u)) break;
            Size = (uint64_t(Ext[0]) << 8) | Ext[1];
        } else if (Size == 127u) {
            break;
        }
        if (Size > 1024u) break;
        uint8_t Mask[4]{};
        Payload.resize(size_t(Size));
        if (!RecvAll(S->Sock, Mask, 4u) || (Size && !RecvAll(S->Sock, Payload.data(), Payload.size()))) break;
        for (size_t I = 0; I < Payload.size(); ++I) Payload[I] ^= Mask[I & 3u];
        if (Opcode == 8u) break;
        if (Opcode == 9u) {
            WsSend(*S, 10u, Payload.data(), Payload.size());
            continue;
        }
        if (Opcode != 1u) continue;
        const std::string Text(Payload.begin(), Payload.end());
        int X = 0;
        int Y = 0;
        if (Text == "a") {
            S->Acked = true;
        } else if (Text == "u") {
            SetPhoneTouch(false, 0, 0);
        } else if (!Text.empty() && (Text[0] == 'd' || Text[0] == 'm') &&
                   std::sscanf(Text.c_str() + 1, "%d %d", &X, &Y) == 2) {
            SetPhoneTouch(true, X, Y);
        }
    }
    SetPhoneTouch(false, 0, 0);
    S->Closed = true;
    FrameCv.notify_all();
}

void EndSession() {
    if (!ActiveSession) return;
    ActiveSession->Closed = true;
    FrameCv.notify_all();
    shutdown(ActiveSession->Sock, SD_BOTH);
    if (ActiveSession->Sender.joinable()) ActiveSession->Sender.join();
    if (ActiveSession->Receiver.joinable()) ActiveSession->Receiver.join();
    if (ActiveSession->Audio.joinable()) ActiveSession->Audio.join();
    Cafe::SndCoreSetPadSink(nullptr);
    closesocket(ActiveSession->Sock);
    delete ActiveSession;
    ActiveSession = nullptr;
    HasClient = false;
    SetPhoneTouch(false, 0, 0);
}

void Reply(SOCKET Sock, const char* StatusText, const char* ContentType, const std::string& Body) {
    const std::string Text =
        std::string("HTTP/1.1 ") + StatusText + "\r\nContent-Type: " + ContentType +
        "\r\nCache-Control: no-store\r\nConnection: close\r\nContent-Length: " + std::to_string(Body.size()) +
        "\r\n\r\n" + Body;
    SendAll(Sock, Text.data(), Text.size());
}

std::string FindHeader(const std::string& Request, const char* Name) {
    std::string Lower = Request;
    std::transform(Lower.begin(), Lower.end(), Lower.begin(), [](unsigned char C) { return char(std::tolower(C)); });
    const std::string Key = std::string("\r\n") + Name + ":";
    const size_t At = Lower.find(Key);
    if (At == std::string::npos) return "";
    size_t Begin = At + Key.size();
    const size_t End = Request.find("\r\n", Begin);
    while (Begin < End && Request[Begin] == ' ') ++Begin;
    return Request.substr(Begin, End - Begin);
}

std::string QueryToken(const std::string& Target) {
    const size_t At = Target.find("t=");
    if (At == std::string::npos || (At && Target[At - 1u] != '?' && Target[At - 1u] != '&')) return "";
    return Target.substr(At + 2u, Target.find('&', At) - (At + 2u));
}

void HandleClient(SOCKET Sock, const sockaddr_in& Peer) {
    DWORD Timeout = 3000;
    setsockopt(Sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&Timeout), sizeof(Timeout));
    std::string Request;
    char Buffer[2048]{};
    while (Request.find("\r\n\r\n") == std::string::npos && Request.size() < 8192u) {
        const int Got = recv(Sock, Buffer, sizeof(Buffer), 0);
        if (Got <= 0) break;
        Request.append(Buffer, static_cast<size_t>(Got));
    }
    const size_t Space1 = Request.find(' ');
    const size_t Space2 = Space1 != std::string::npos ? Request.find(' ', Space1 + 1u) : std::string::npos;
    if (Request.compare(0, 4, "GET ") != 0 || Space2 == std::string::npos) {
        closesocket(Sock);
        return;
    }
    const std::string Target = Request.substr(Space1 + 1u, Space2 - Space1 - 1u);
    const std::string Path = Target.substr(0, Target.find('?'));
    const bool TokenOk = QueryToken(Target) == AuthToken;
    if (Path == "/" || Path == "/index.html") {
        if (TokenOk) {
            Reply(Sock, "200 OK", "text/html; charset=utf-8", PageHtml);
        } else {
            Reply(Sock, "403 Forbidden", "text/plain; charset=utf-8",
                  "Wrong link: open the address shown in the game (ESC menu, GamePad).");
        }
        closesocket(Sock);
        return;
    }
    const std::string Key = FindHeader(Request, "sec-websocket-key");
    if (Path != "/ws" || Key.empty() || !TokenOk) {
        Reply(Sock, TokenOk ? "404 Not Found" : "403 Forbidden", "text/plain", "");
        closesocket(Sock);
        return;
    }
    uint8_t Digest[20]{};
    if (!ComputeSha1(Key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11", Digest)) {
        closesocket(Sock);
        return;
    }
    const std::string Accept = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                               "Sec-WebSocket-Accept: " +
                               Base64Encode(Digest, 20u) + "\r\n\r\n";
    if (!SendAll(Sock, Accept.data(), Accept.size())) {
        closesocket(Sock);
        return;
    }
    if (ActiveSession) {
        static constexpr char Taken[] = "Another device took over the GamePad.";
        WsSend(*ActiveSession, 1u, Taken, sizeof(Taken) - 1u);
        EndSession();
    }
    Timeout = 0;
    setsockopt(Sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&Timeout), sizeof(Timeout));
    const BOOL NoDelay = TRUE;
    setsockopt(Sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&NoDelay), sizeof(NoDelay));
    ActiveSession = new Session();
    ActiveSession->Sock = Sock;
    ActiveSession->Sender = std::thread(SenderLoop, ActiveSession);
    ActiveSession->Receiver = std::thread(ReceiverLoop, ActiveSession);
    {
        std::lock_guard Lock(AudioLock);
        AudioRing.clear();
    }
    ActiveSession->Audio = std::thread(AudioLoop, ActiveSession);
    Cafe::SndCoreSetPadSink(AudioSink);
    HasClient = true;
    const std::string PeerStr = IpToText(Peer.sin_addr);
    SetInfo("", PeerStr);
    Utils::TraceLog(Utils::LogLevel::Info, "phone", "GamePad phone connected: %s", PeerStr.c_str());
}

void ServerLoop() {
    while (!StopFlag) {
        if (ActiveSession && ActiveSession->Closed) {
            EndSession();
            SetInfo("", "");
            Utils::TraceLog(Utils::LogLevel::Info, "phone", "GamePad phone disconnected");
        }
        fd_set Read;
        FD_ZERO(&Read);
        FD_SET(ListenSocket, &Read);
        timeval Wait{0, 200000};
        if (select(0, &Read, nullptr, nullptr, &Wait) <= 0) continue;
        sockaddr_in Peer{};
        int Size = sizeof(Peer);
        const SOCKET Sock = accept(ListenSocket, reinterpret_cast<sockaddr*>(&Peer), &Size);
        if (Sock == INVALID_SOCKET) continue;
        if (!IsPrivatePeer(Peer)) {
            closesocket(Sock);
            continue;
        }
        HandleClient(Sock, Peer);
    }
    EndSession();
}

bool IsVirtualAdapter(const IP_ADAPTER_ADDRESSES* Adapter) {
    std::wstring Name = std::wstring(Adapter->FriendlyName ? Adapter->FriendlyName : L"") + L" " +
                        (Adapter->Description ? Adapter->Description : L"");
    for (auto& C : Name) C = static_cast<wchar_t>(std::towlower(C));
    static constexpr const wchar_t* Skip[] = {L"virtual",   L"hyper-v",  L"vethernet", L"vpn",      L"wsl",  L"vmware",
                                              L"vbox",      L"tap",      L"tailscale", L"zerotier", L"nord", L"wireguard",
                                              L"bluetooth", L"loopback", L"radmin",    L"hamachi"};
    for (const wchar_t* Sub : Skip) {
        if (Name.find(Sub) != std::wstring::npos) return true;
    }
    return false;
}

std::vector<std::string> FindUrls() {
    std::vector<std::pair<int, std::string>> Found;
    ULONG Size = 16384;
    std::vector<uint8_t> Buffer(Size);
    auto* List = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(Buffer.data());
    ULONG Result =
        GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_DNS_SERVER, nullptr, List, &Size);
    if (Result == ERROR_BUFFER_OVERFLOW) {
        Buffer.resize(Size);
        List = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(Buffer.data());
        Result =
            GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_DNS_SERVER, nullptr, List, &Size);
    }
    if (Result == NO_ERROR) {
        for (auto* A = List; A; A = A->Next) {
            if (A->OperStatus != IfOperStatusUp || A->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            for (auto* U = A->FirstUnicastAddress; U; U = U->Next) {
                const auto* In = reinterpret_cast<const sockaddr_in*>(U->Address.lpSockaddr);
                if (In->sin_family != AF_INET || !IsPrivatePeer(*In) || (ntohl(In->sin_addr.s_addr) >> 24) == 127u) {
                    continue;
                }
                int Score = 0;
                if (!IsVirtualAdapter(A)) Score += 4;
                if (A->FirstGatewayAddress) Score += 2;
                if (A->IfType == IF_TYPE_IEEE80211) Score += 1;
                if ((ntohl(In->sin_addr.s_addr) >> 16) == 0xA9FEu) Score -= 6;
                Found.push_back(
                    {Score, "http://" + IpToText(In->sin_addr) + ":" + std::to_string(ActivePort) + "/?t=" + AuthToken});
            }
        }
    }
    std::stable_sort(Found.begin(), Found.end(), [](const auto& A, const auto& B) { return A.first > B.first; });
    std::vector<std::string> Out;
    for (const auto& F : Found) Out.push_back(F.second);
    if (Out.empty()) Out.push_back("http://127.0.0.1:" + std::to_string(ActivePort) + "/?t=" + AuthToken);
    return Out;
}

} // namespace

void Start(int PortNum) {
    if (ServerThread.joinable()) Stop();
    WSADATA Data{};
    WSAStartup(MAKEWORD(2, 2), &Data);
    ActivePort = PortNum;
    AuthToken = RandomToken();
    StopFlag = false;
    ListenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in Addr{};
    Addr.sin_family = AF_INET;
    Addr.sin_addr.s_addr = htonl(INADDR_ANY);
    Addr.sin_port = htons(static_cast<uint16_t>(PortNum));
    if (ListenSocket == INVALID_SOCKET ||
        bind(ListenSocket, reinterpret_cast<sockaddr*>(&Addr), sizeof(Addr)) != 0 ||
        listen(ListenSocket, 4) != 0) {
        SetInfo("Port " + std::to_string(PortNum) + " is busy: change phone_port in settings.ini.", "");
        Utils::TraceLog(Utils::LogLevel::Error, "phone", "GamePad phone server: port %d unavailable (%d)", PortNum,
                        WSAGetLastError());
        if (ListenSocket != INVALID_SOCKET) closesocket(ListenSocket);
        ListenSocket = INVALID_SOCKET;
        WSACleanup();
        return;
    }
    SetInfo("", "");
    {
        std::lock_guard Lock(InfoLock);
        CachedUrls = FindUrls();
        CachedUrlsTime = std::chrono::steady_clock::now();
    }
    ServerThread = std::thread(ServerLoop);
    Utils::TraceLog(Utils::LogLevel::Info, "phone", "GamePad phone server on port %d", PortNum);
}

void Stop() {
    if (!ServerThread.joinable()) {
        SetInfo("", "");
        return;
    }
    StopFlag = true;
    ServerThread.join();
    closesocket(ListenSocket);
    ListenSocket = INVALID_SOCKET;
    SetInfo("", "");
    WSACleanup();
}

bool Running() {
    return ServerThread.joinable();
}

int Port() {
    return ActivePort;
}

bool WantsFrames() {
    return HasClient.load(std::memory_order_relaxed);
}

void Sink(const uint8_t* Rgba, uint32_t Width, uint32_t Height) {
    if (!WantFrame.load(std::memory_order_relaxed)) return;
    std::unique_lock Lock(FrameLock, std::try_to_lock);
    if (!Lock.owns_lock() || !WantFrame) return;
    FrameRgba.assign(Rgba, Rgba + size_t(Width) * Height * 4u);
    FrameW = Width;
    FrameH = Height;
    ++FrameSeq;
    WantFrame = false;
    Lock.unlock();
    FrameCv.notify_one();
}

std::vector<std::string> Urls() {
    std::lock_guard Lock(InfoLock);
    if (!Running()) return {};
    if (std::chrono::steady_clock::now() - CachedUrlsTime > std::chrono::seconds(5)) {
        CachedUrls = FindUrls();
        CachedUrlsTime = std::chrono::steady_clock::now();
    }
    return CachedUrls;
}

std::string Status() {
    std::lock_guard Lock(InfoLock);
    if (!LastError.empty()) return LastError;
    if (!Running()) return "";
    if (!PeerIp.empty()) return "Phone connected (" + PeerIp + ").";
    return "Open the address on a phone on the same Wi-Fi. Nothing loads? Allow Splatoon in the Windows "
           "firewall for private networks.";
}

} // namespace SplatPortEngine::Runtime::GameManager::PadRemote

#else

namespace SplatPortEngine::Runtime::GameManager::PadRemote {

void Start(int) {}
void Stop() {}
bool Running() {
    return false;
}
int Port() {
    return 0;
}
bool WantsFrames() {
    return false;
}
void Sink(const uint8_t*, uint32_t, uint32_t) {}
std::vector<std::string> Urls() {
    return {};
}
std::string Status() {
    return "Windows only for now.";
}

} // namespace SplatPortEngine::Runtime::GameManager::PadRemote

#endif
