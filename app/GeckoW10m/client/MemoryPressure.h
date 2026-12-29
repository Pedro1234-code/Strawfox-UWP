#pragma once

#include <windows.h>
#include <winrt/Windows.System.h>
#include <cstdint>
#include <mutex>

namespace gecko_w10m::client {

// Events may precede XUL loading or arrive on different threads. Read the
// current level inside the lock so an older callback cannot undo a decrease.
// The engine rate-limits collection itself. Never throttle level transitions.
inline void SyncMemoryPressure(bool fromEvent = false) noexcept {
  static std::mutex mutex;
  static int32_t lastLevel = -1;
  try {
    HMODULE xul = ::GetModuleHandleW(L"xul.dll");
    if (!xul) return;
    using Notify = void(__cdecl*)(int32_t);
    auto notify = reinterpret_cast<Notify>(
        ::GetProcAddress(xul, "gecko_w10m_memory_pressure"));
    if (!notify) return;

    std::lock_guard<std::mutex> guard(mutex);
    const auto level = static_cast<int32_t>(
        winrt::Windows::System::MemoryManager::AppMemoryUsageLevel());
    if (fromEvent || level != lastLevel) {
      notify(level);
      lastLevel = level;
    }
  } catch (const winrt::hresult_error&) {
    // MemoryManager can be unavailable during activation or suspension.
  }
}

}  // namespace gecko_w10m::client
