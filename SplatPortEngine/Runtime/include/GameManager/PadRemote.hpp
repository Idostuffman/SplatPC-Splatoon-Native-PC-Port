#pragma once

// PadRemote: the GamePad screen and its touch on a phone browser (same local network).
// A small HTTP + WebSocket server on a thread of its own, started only while the menu option is on.
// The phone page shows the GamePad picture (JPEG) and sends one touch back; the game sends the next
// picture only once the phone has shown the previous one, so nothing ever queues.

#include <cstdint>
#include <string>
#include <vector>

namespace SplatPortEngine::Runtime::GameManager::PadRemote {

void Start(int Port);
void Stop();
bool Running();
int Port();

// A phone is connected: the GPU copy of the GamePad picture must run.
bool WantsFrames();

// Render thread: the GamePad picture (RGBA8); never blocks, copies only when the phone is ready.
void Sink(const uint8_t* Rgba, uint32_t Width, uint32_t Height);

// Addresses to open on the phone, most plausible first (private IPv4, Wi-Fi/Ethernet, not VPN/virtual).
std::vector<std::string> Urls();

// One line for the menu: connected, waiting, or why the server could not start.
std::string Status();

} // namespace SplatPortEngine::Runtime::GameManager::PadRemote
