#include "pch.h"

#include <optional>
#include <vector>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Storage.Streams.h>

#include "client/EngineView.h"
#include "client/MemoryPressure.h"
#include <winrt/Windows.System.Profile.h>

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <robuffer.h>
#include <wrl.h>
#include <chrono>
#include <future>
#include <winrt/Windows.Media.Devices.h>

#pragma comment(lib, "mmdevapi.lib")
#include <windows.ui.xaml.media.dxinterop.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>

#include "client/DrmBridge.h"
#include "client/DownloadBroker.h"
#include "client/Log.h"
#include "engine/CrashProbe.h"
#include "engine/OverlayProbe.h"
#include <winrt/Windows.Foundation.Metadata.h>

#include "winrt/Windows.Graphics.Display.h"
#include "winrt/Windows.Gaming.Input.h"
#include "winrt/Windows.UI.Core.h"
#include "winrt/Windows.UI.Input.h"
#include "winrt/Windows.UI.Xaml.Input.h"
#include "winrt/Windows.UI.Xaml.Media.h"

using namespace winrt::Windows::UI::Xaml;
using namespace winrt::Windows::UI::Xaml::Controls;
namespace Input = winrt::Windows::UI::Xaml::Input;
using namespace winrt::Windows::UI::Xaml::Media;
using namespace winrt::Windows::UI::Xaml::Media::Imaging;
using winrt::Windows::Foundation::Metadata::ApiInformation;
using winrt::Windows::UI::ViewManagement::InputPane;
using winrt::Windows::UI::ViewManagement::StatusBar;

namespace gecko_w10m::client {

namespace {
// The UI thread's dispatcher, kept for the launcher callback, which is called
// from Gecko's threads and has no way to ask for one.
winrt::Windows::UI::Core::CoreDispatcher gUiDispatcher{nullptr};

struct CaptureActivationResult {
  HRESULT status;
  winrt::com_ptr<IAudioClient> client;
};

class CaptureActivationHandler final
    : public Microsoft::WRL::RuntimeClass<
          Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
          IActivateAudioInterfaceCompletionHandler, Microsoft::WRL::FtmBase> {
 public:
  explicit CaptureActivationHandler(
      std::shared_ptr<std::promise<CaptureActivationResult>> result)
      : result_(std::move(result)) {}

  HRESULT STDMETHODCALLTYPE ActivateCompleted(
      IActivateAudioInterfaceAsyncOperation* operation) override {
    HRESULT activation = E_FAIL;
    winrt::com_ptr<::IUnknown> object;
    HRESULT status = operation->GetActivateResult(&activation, object.put());
    CaptureActivationResult result{FAILED(status) ? status : activation, {}};
    if (SUCCEEDED(result.status)) {
      result.status = object ? object->QueryInterface(
                                   __uuidof(IAudioClient), result.client.put_void())
                             : E_NOINTERFACE;
    }
    result_->set_value(std::move(result));
    return S_OK;
  }

 private:
  std::shared_ptr<std::promise<CaptureActivationResult>> result_;
};

HRESULT UwpDefaultCaptureClient(void** client) {
  if (client) {
    *client = nullptr;
  }
  try {
    if (!gUiDispatcher || gUiDispatcher.HasThreadAccess()) {
      return E_ILLEGAL_METHOD_CALL;
    }

    auto result = std::make_shared<std::promise<CaptureActivationResult>>();
    auto pending = result->get_future();
    gUiDispatcher.RunAsync(
        winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
        [result, activate = client != nullptr]() {
          try {
            using namespace winrt::Windows::Media::Devices;
            auto id = MediaDevice::GetDefaultAudioCaptureId(
                AudioDeviceRole::Communications);
            if (id.empty()) {
              id = MediaDevice::GetDefaultAudioCaptureId(AudioDeviceRole::Default);
            }
            if (id.empty() || !activate) {
              result->set_value({id.empty() ? HRESULT_FROM_WIN32(ERROR_NOT_FOUND)
                                           : S_OK, {}});
              return;
            }
            auto handler = Microsoft::WRL::Make<CaptureActivationHandler>(result);
            if (!handler) {
              result->set_value({E_OUTOFMEMORY, {}});
              return;
            }
            winrt::com_ptr<IActivateAudioInterfaceAsyncOperation> operation;
            HRESULT hr = ActivateAudioInterfaceAsync(
                id.c_str(), __uuidof(IAudioClient), nullptr, handler.Get(),
                operation.put());
            if (FAILED(hr)) {
              result->set_value({hr, {}});
            }
          } catch (winrt::hresult_error const& error) {
            result->set_value({error.code(), {}});
          } catch (...) {
            result->set_value({E_FAIL, {}});
          }
        });

    if (pending.wait_for(client ? std::chrono::seconds(30)
                                : std::chrono::seconds(2)) !=
        std::future_status::ready) {
      return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    }
    auto response = pending.get();
    if (client && SUCCEEDED(response.status)) {
      *client = response.client.detach();
    }
    return response.status;
  } catch (winrt::hresult_error const& error) {
    return error.code();
  } catch (...) {
    return E_FAIL;
  }
}
EngineView* gActiveEngineView = nullptr;
bool gXboxAbsolutePointer = false;

std::mutex gClipboardMutex;
std::wstring gClipboardText;
std::atomic<uint32_t> gClipboardSequence{1};
std::once_flag gClipboardWatchOnce;
bool gGamepadHelpShowing = false;
bool gGamepadHelpAccepted = false;
std::once_flag gGamepadWatchOnce;
std::atomic<bool> gGamepadListChanged{true};
std::atomic<bool> gGamepadEventsAvailable{false};

struct ClipboardBroker {
  int32_t (*writeText)(const uint16_t*, int32_t);
  int32_t (*readText)(uint16_t*, int32_t);
  void (*clear)();
  uint32_t (*sequence)();
};

void StoreClipboardText(std::wstring text) {
  std::lock_guard<std::mutex> lock(gClipboardMutex);
  if (gClipboardText == text) return;
  gClipboardText = std::move(text);
  ++gClipboardSequence;
}

constexpr int32_t kMaxClipboardImageBytes = 64 * 1024 * 1024;
constexpr uint64_t kMaxClipboardImagePixels = 16 * 1024 * 1024;
std::vector<uint8_t> gClipboardImage;
uint64_t gClipboardImageGeneration = 0;
uint64_t gClipboardReadGeneration = 0;

using winrt::Windows::ApplicationModel::DataTransfer::Clipboard;
using winrt::Windows::ApplicationModel::DataTransfer::DataPackage;
using winrt::Windows::ApplicationModel::DataTransfer::DataPackageView;
using winrt::Windows::ApplicationModel::DataTransfer::StandardDataFormats;
using namespace winrt::Windows::Storage::Streams;

void StoreClipboardImage(uint64_t generation, std::vector<uint8_t> image) {
  std::lock_guard<std::mutex> lock(gClipboardMutex);
  if (generation == gClipboardReadGeneration && gClipboardImage != image) {
    gClipboardImage = std::move(image);
    ++gClipboardSequence;
  }
}

winrt::fire_and_forget RefreshClipboardImage(DataPackageView content,
                                           uint64_t generation) {
  using namespace winrt::Windows::Graphics::Imaging;
  try {
    if (content && content.Contains(StandardDataFormats::Bitmap())) {
      auto reference = co_await content.GetBitmapAsync();
      auto source = co_await reference.OpenReadAsync();
      if (source.Size() && source.Size() <= kMaxClipboardImageBytes) {
        auto decoder = co_await BitmapDecoder::CreateAsync(source);
        if (uint64_t{decoder.PixelWidth()} * decoder.PixelHeight() <=
            kMaxClipboardImagePixels) {
          IRandomAccessStream png = source;
          if (decoder.DecoderInformation().CodecId() !=
              BitmapDecoder::PngDecoderId()) {
            auto bitmap = co_await decoder.GetSoftwareBitmapAsync();
            png = InMemoryRandomAccessStream();
            auto encoder =
                co_await BitmapEncoder::CreateAsync(BitmapEncoder::PngEncoderId(),
                                                    png);
            encoder.SetSoftwareBitmap(bitmap);
            co_await encoder.FlushAsync();
          }
          const uint64_t size = png.Size();
          if (size && size <= kMaxClipboardImageBytes) {
            std::vector<uint8_t> image(static_cast<size_t>(size));
            DataReader reader(png.GetInputStreamAt(0));
            if (co_await reader.LoadAsync(static_cast<uint32_t>(size)) == size) {
              reader.ReadBytes(image);
              StoreClipboardImage(generation, std::move(image));
              co_return;
            }
          }
        }
      }
    }
  } catch (...) {
  }
  StoreClipboardImage(generation, {});
}

winrt::fire_and_forget PublishClipboardImage(std::vector<uint8_t> image,
                                           std::optional<std::wstring> text,
                                           uint64_t generation) {
  try {
    InMemoryRandomAccessStream stream;
    DataWriter writer(stream.GetOutputStreamAt(0));
    writer.WriteBytes(image);
    if (co_await writer.StoreAsync() != image.size()) {
      co_return;
    }
    writer.DetachStream();

    {
      std::lock_guard<std::mutex> lock(gClipboardMutex);
      if (generation != gClipboardImageGeneration) {
        co_return;
      }
    }

    DataPackage package;
    package.SetBitmap(RandomAccessStreamReference::CreateFromStream(stream));
    if (text) {
      package.SetText(winrt::hstring(*text));
    }
    Clipboard::SetContent(package);
    Clipboard::Flush();
  } catch (winrt::hresult_error const& error) {
    Log::Write(L"clipboard: system image write failed",
               std::wstring(error.message()));
  } catch (...) {
  }
}

int32_t WriteClipboardImage(const uint8_t* data, int32_t size,
                            const uint16_t* text, int32_t length) noexcept {
  if (!data || size <= 0 || size > kMaxClipboardImageBytes || length < 0 ||
      !gUiDispatcher) {
    return 0;
  }
  try {
    std::vector<uint8_t> image(data, data + size);
    std::optional<std::wstring> value;
    if (text) {
      value.emplace(reinterpret_cast<const wchar_t*>(text),
                    static_cast<size_t>(length));
    }
    uint64_t generation;
    {
      std::lock_guard<std::mutex> lock(gClipboardMutex);
      gClipboardImage = image;
      gClipboardText = value.value_or(std::wstring{});
      generation = ++gClipboardImageGeneration;
      ++gClipboardReadGeneration;
      ++gClipboardSequence;
    }
    gUiDispatcher.RunAsync(
        winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
        [image = std::move(image), value = std::move(value), generation]() mutable {
          PublishClipboardImage(std::move(image), std::move(value), generation);
        });
    return 1;
  } catch (...) {
    return 0;
  }
}

int32_t ReadClipboardImage(uint8_t* destination, int32_t capacity) noexcept {
  std::lock_guard<std::mutex> lock(gClipboardMutex);
  const auto size = static_cast<int32_t>(gClipboardImage.size());
  if (destination) {
    if (capacity != size) {
      return -1;
    }
    if (size) {
      memcpy(destination, gClipboardImage.data(), size);
    }
  }
  return size;
}

void RefreshClipboard() noexcept {
  if (!gUiDispatcher) return;
  try {
    gUiDispatcher.RunAsync(
        winrt::Windows::UI::Core::CoreDispatcherPriority::Normal, [] {
          try {
            using winrt::Windows::ApplicationModel::DataTransfer::Clipboard;
            using winrt::Windows::ApplicationModel::DataTransfer::
                StandardDataFormats;
            auto content = Clipboard::GetContent();
            uint64_t generation;
            {
              std::lock_guard<std::mutex> lock(gClipboardMutex);
              generation = ++gClipboardReadGeneration;
            }
            RefreshClipboardImage(content, generation);
            if (!content || !content.Contains(StandardDataFormats::Text())) {
              StoreClipboardText({});
              return;
            }
            auto operation = content.GetTextAsync();
            operation.Completed([](auto const& completed,
                winrt::Windows::Foundation::AsyncStatus status) {
              if (status !=
                  winrt::Windows::Foundation::AsyncStatus::Completed) {
                return;
              }
              try {
                StoreClipboardText(completed.GetResults().c_str());
              } catch (...) {
              }
            });
          } catch (...) {}
        });
  } catch (...) {}
}

int32_t WriteClipboardText(const uint16_t* text, int32_t length) noexcept {
  if (!text || length < 0 || !gUiDispatcher) return 0;
  try {
    std::wstring value(reinterpret_cast<const wchar_t*>(text),
                       static_cast<size_t>(length));
    StoreClipboardText(value);
    gUiDispatcher.RunAsync(
        winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
        [value = std::move(value)] {
          try {
            using winrt::Windows::ApplicationModel::DataTransfer::Clipboard;
            using winrt::Windows::ApplicationModel::DataTransfer::DataPackage;
            DataPackage package;
            package.SetText(winrt::hstring(value));
            Clipboard::SetContent(package);
            Clipboard::Flush();
          } catch (winrt::hresult_error const& error) {
            Log::Write(L"clipboard: system write failed",
                       std::wstring(error.message()));
          }
        });
    return 1;
  } catch (...) {
    return 0;
  }
}

int32_t ReadClipboardText(uint16_t* destination, int32_t capacity) noexcept {
  try {
    std::lock_guard<std::mutex> lock(gClipboardMutex);
    const int32_t length = static_cast<int32_t>(gClipboardText.size());
    if (!destination || capacity == 0) return length;
    if (capacity < length) return -1;
    if (length) {
      memcpy(destination, gClipboardText.data(),
             static_cast<size_t>(length) * sizeof(uint16_t));
    }
    return length;
  } catch (...) {
    return -1;
  }
}

void ClearClipboard() noexcept {
  {
    std::lock_guard<std::mutex> lock(gClipboardMutex);
    ++gClipboardImageGeneration;
    ++gClipboardReadGeneration;
    gClipboardImage.clear();
    gClipboardText.clear();
    ++gClipboardSequence;
  }
  if (!gUiDispatcher) return;
  try {
    gUiDispatcher.RunAsync(
        winrt::Windows::UI::Core::CoreDispatcherPriority::Normal, [] {
          try {
            winrt::Windows::ApplicationModel::DataTransfer::Clipboard::Clear();
          } catch (...) {}
        });
  } catch (...) {}
}

uint32_t ClipboardSequence() noexcept { return gClipboardSequence.load(); }
const ClipboardBroker gClipboardBroker{&WriteClipboardText, &ReadClipboardText,
                                       &ClearClipboard, &ClipboardSequence};
bool gClipboardBrokerInstalled = false;
}  // namespace

namespace {
// Set by ANGLE's logger, which is a plain function pointer and can carry no
// state of its own.
std::atomic<bool> g_panelPresenting{false};

// The video layer's panel and the engine's acknowledgement entry point, for
// the static callbacks the engine's compositor thread calls.
winrt::Windows::UI::Xaml::Controls::SwapChainPanel gVideoPanel{nullptr};
std::atomic<void (*)(uint32_t)> gVideoAck{nullptr};
double gRawPerView = 1.0;

// The browser's panel, which the video panel lies under or above.
winrt::Windows::UI::Xaml::Controls::SwapChainPanel gBrowserPanel{nullptr};

// The video's last placement, in the browser surface's pixels, and the rows
// and columns cut off its visible part while the panel is above the
// browser's (for a band the page draws over the video's edge).
struct VideoPlacement {
  int32_t x = 0, y = 0, width = 0, height = 0;
  int32_t clipX = 0, clipY = 0, clipWidth = 0, clipHeight = 0;
  int32_t chainWidth = 0, chainHeight = 0;
  // How far the engine turned the frames in the chain, clockwise; the panel
  // turns them back.
  int32_t rotation = 0;
  int32_t trimTop = 0, trimBottom = 0, trimLeft = 0, trimRight = 0;
  bool above = false;
  // The content host's background, taken away while the video is above.
  winrt::Windows::UI::Xaml::Controls::Border host{nullptr};
  winrt::Windows::UI::Xaml::Media::Brush hostBackground{nullptr};
};
VideoPlacement gVideoPlacement;

// The panel's transform: from the chain's pixels to the video's place in
// view pixels. Everything arrives in the browser surface's pixels, which are
// the display's. A swap chain given to a SwapChainPanel is shown one of its
// pixels per view pixel, whatever the display's density -- the browser's own
// panel has ANGLE undo that with a matrix transform -- so the panel is
// chain-sized in view pixels, and this takes it to the video's place. Only
// the display's density goes into it: the panel's CompositionScale already
// includes the transform set here, and computing from it fed each placement
// the last one's scale -- the video showed magnified.
//
// Frames the engine turned (in landscape, so that the display has nothing
// left to turn: see Rotator in GeckoW10mVideoLayer.cpp) are turned back
// here. XAML applies scale, then rotation (clockwise, about the origin),
// then translation; the translation puts the turned box back on the video.
CompositeTransform VideoTransform() {
  const VideoPlacement& p = gVideoPlacement;
  const double raw = gRawPerView > 0 ? gRawPerView : 1.0;
  const double left = p.x / raw, top = p.y / raw;
  const double width = p.width / raw, height = p.height / raw;
  const int32_t back = (360 - p.rotation) % 360;
  const bool quarter = back == 90 || back == 270;
  CompositeTransform t;
  // The chain is the frame's size, swapped for a quarter turn.
  t.ScaleX((quarter ? height : width) / p.chainWidth);
  t.ScaleY((quarter ? width : height) / p.chainHeight);
  t.Rotation(back);
  switch (back) {
    case 90:  // (u, v) -> (-v, u)
      t.TranslateX(left + width);
      t.TranslateY(top);
      break;
    case 180:  // (u, v) -> (-u, -v)
      t.TranslateX(left + width);
      t.TranslateY(top + height);
      break;
    case 270:  // (u, v) -> (v, -u)
      t.TranslateX(left);
      t.TranslateY(top + height);
      break;
    default:
      t.TranslateX(left);
      t.TranslateY(top);
      break;
  }
  return t;
}

// The part of the video the page shows, less the trimmed rows and columns,
// as the panel's clip in its own units (chain pixels, before the transform)
// -- and no clip at all when all of it shows: a clipped layer may be one the
// display cannot take as an overlay. True when the panel is clipped.
bool ApplyVideoClip(CompositeTransform const& aTransform) {
  const VideoPlacement& p = gVideoPlacement;
  if (!gVideoPanel || p.width <= 0 || p.height <= 0) {
    return false;
  }
  const int32_t clipX = p.clipX + p.trimLeft;
  const int32_t clipY = p.clipY + p.trimTop;
  const int32_t clipWidth =
      (std::max)(0, p.clipWidth - p.trimLeft - p.trimRight);
  const int32_t clipHeight =
      (std::max)(0, p.clipHeight - p.trimTop - p.trimBottom);
  const bool whole = clipX == p.x && clipY == p.y && clipWidth == p.width &&
                     clipHeight == p.height;
  if (whole) {
    gVideoPanel.Clip(nullptr);
    return false;
  }
  const double raw = gRawPerView > 0 ? gRawPerView : 1.0;
  const winrt::Windows::Foundation::Rect shown{
      static_cast<float>(clipX / raw), static_cast<float>(clipY / raw),
      static_cast<float>(clipWidth / raw), static_cast<float>(clipHeight / raw)};
  RectangleGeometry clip;
  clip.Rect(aTransform.Inverse().TransformBounds(shown));
  gVideoPanel.Clip(clip);
  return true;
}

bool ApplyVideoClip() { return ApplyVideoClip(VideoTransform()); }

// How far the display turns what the app draws, clockwise, for the engine
// to turn video frames ahead of it (the DirectX samples' display rotation).
int32_t DisplayRotation() {
  using winrt::Windows::Graphics::Display::DisplayInformation;
  using winrt::Windows::Graphics::Display::DisplayOrientations;
  try {
    auto info = DisplayInformation::GetForCurrentView();
    const auto native = info.NativeOrientation();
    const auto current = info.CurrentOrientation();
    if (native == DisplayOrientations::Portrait) {
      switch (current) {
        case DisplayOrientations::Landscape:
          return 270;
        case DisplayOrientations::PortraitFlipped:
          return 180;
        case DisplayOrientations::LandscapeFlipped:
          return 90;
        default:
          return 0;
      }
    }
    switch (current) {
      case DisplayOrientations::Portrait:
        return 90;
      case DisplayOrientations::LandscapeFlipped:
        return 180;
      case DisplayOrientations::PortraitFlipped:
        return 270;
      default:
        return 0;
    }
  } catch (...) {
    return 0;
  }
}

std::atomic<void (*)(int32_t)> gVideoRotation{nullptr};

void TellVideoRotation() {
  if (auto tell = gVideoRotation.load()) {
    const int32_t degrees = DisplayRotation();
    tell(degrees);
    Log::Write(L"video layer: the display turns the picture " +
               std::to_wstring(degrees) + L" degrees");
  }
}

// The video panel above the browser's or under it, made exactly as in build
// 132's test, the one arrangement the display took as a hardware overlay:
// moved in the tree to just after the browser's panel, laid out at no size
// of its own (a swap chain shows from the panel's origin whatever its size),
// and nothing under it -- the content host's background taken away. Under
// the browser everything is put back.
void StackVideoPanel(bool above) {
  VideoPlacement& p = gVideoPlacement;
  if (!gVideoPanel || p.above == above) {
    return;
  }
  p.above = above;
  auto grid = gVideoPanel.Parent()
                  .try_as<winrt::Windows::UI::Xaml::Controls::Panel>();
  if (grid && gBrowserPanel) {
    uint32_t index = 0;
    if (grid.Children().IndexOf(gVideoPanel, index)) {
      grid.Children().RemoveAt(index);
    }
    uint32_t browser = 0;
    if (grid.Children().IndexOf(gBrowserPanel, browser)) {
      grid.Children().InsertAt(above ? browser + 1 : browser, gVideoPanel);
    }
  }
  if (above) {
    gVideoPanel.Width(std::numeric_limits<double>::quiet_NaN());
    gVideoPanel.Height(std::numeric_limits<double>::quiet_NaN());
    if (!p.host && grid) {
      p.host = grid.Parent()
                   .try_as<winrt::Windows::UI::Xaml::Controls::Border>();
    }
    if (p.host) {
      p.hostBackground = p.host.Background();
      p.host.Background(nullptr);
    }
  } else {
    if (p.chainWidth > 0 && p.chainHeight > 0) {
      gVideoPanel.Width(p.chainWidth);
      gVideoPanel.Height(p.chainHeight);
    }
    if (p.host && p.hostBackground) {
      p.host.Background(p.hostBackground);
    }
  }
}
}  // namespace


EngineView::EngineView(int32_t pixelWidth, int32_t pixelHeight,
                       double rawPerView, bool withPanel,
                       bool usePhysicalScreenRoom)
    : fullWidth_(pixelWidth),
      fullHeight_(pixelHeight),
      rawPerView_(rawPerView > 0 ? rawPerView : 1.0),
      usePhysicalScreenRoom_(usePhysicalScreenRoom) {
  try {
    gXboxAbsolutePointer =
        winrt::Windows::System::Profile::AnalyticsInfo::VersionInfo()
            .DeviceFamily() == L"Windows.Xbox";
    xboxGamepad_ = gXboxAbsolutePointer &&
        ::SetEnvironmentVariableW(L"GECKO_W10M_XBOX_GAMEPAD", L"1");
    if (xboxGamepad_) {
      ::_putenv_s("GECKO_W10M_XBOX_GAMEPAD", "1");
    }
  } catch (winrt::hresult_error const&) {
  }
  gActiveEngineView = this;
  // What the engine presents to when it draws on the GPU. Normally created
  // whether or not that succeeds: it stays empty and invisible under the
  // picture if the engine falls back to drawing in software, so there is no
  // mode to switch and no way for the two to disagree.
  //
  // Except on the launches that leave it out entirely. The window is hidden
  // by the shell at the engine's first paint with no GPU frame, no swap
  // chain and no EGL surface anywhere -- and this object is the one thing
  // this shell has that the builds which lived did not. It has been taken
  // out of the tree before and the window was hidden anyway; it has never
  // been not made.
  if (withPanel) {
    panel_ = SwapChainPanel();
    panel_.HorizontalAlignment(HorizontalAlignment::Stretch);
    panel_.VerticalAlignment(VerticalAlignment::Stretch);
    // Whether a video could have a display layer of its own; asks, changes
    // nothing ("overlay:" lines in the log). Only with verbose logs: it makes
    // a device and two swap chains of its own at launch.
    if (Log::Verbose()) {
      engine::ProbeVideoOverlay(panel_);
    }
    // Under the browser's panel: where a playing video goes, as a hardware
    // overlay, seen through a transparent hole the browser leaves for it.
    // Placed and sized by the engine; top-left, since its transform is
    // computed from the panel's origin, which is the browser panel's origin.
    video_panel_ = SwapChainPanel();
    video_panel_.HorizontalAlignment(HorizontalAlignment::Left);
    video_panel_.VerticalAlignment(VerticalAlignment::Top);
    video_panel_.IsHitTestVisible(false);
    video_panel_.Visibility(Visibility::Collapsed);
    gVideoPanel = video_panel_;
    gBrowserPanel = panel_;
    gRawPerView = rawPerView_;
  } else {
    panelWithheld_ = true;
  }

  try {
    gUiDispatcher =
        winrt::Windows::UI::Core::CoreWindow::GetForCurrentThread().Dispatcher();
  } catch (winrt::hresult_error const&) {
  }

  std::call_once(gClipboardWatchOnce, [] {
    try {
      winrt::Windows::ApplicationModel::DataTransfer::Clipboard::ContentChanged(
          [](auto const&, auto const&) { RefreshClipboard(); });
      RefreshClipboard();
    } catch (winrt::hresult_error const& error) {
      Log::Write(L"clipboard: system clipboard unavailable",
                 std::wstring(error.message()));
    }
  });

  std::call_once(gGamepadWatchOnce, [] {
    try {
      using winrt::Windows::Gaming::Input::Gamepad;
      Gamepad::GamepadAdded([](auto const&, auto const&) {
        gGamepadListChanged.store(true, std::memory_order_relaxed);
      });
      Gamepad::GamepadRemoved([](auto const&, auto const&) {
        gGamepadListChanged.store(true, std::memory_order_relaxed);
      });
      gGamepadEventsAvailable.store(true, std::memory_order_relaxed);
    } catch (winrt::hresult_error const&) {
    }
  });

  image_ = Image();
  // The engine paints a whole window; show all of it, keeping its shape. The
  // headless screen it was given has the window's aspect, so this costs at
  // most a small uniform scale.
  image_.Stretch(Stretch::Uniform);
  image_.HorizontalAlignment(HorizontalAlignment::Stretch);
  image_.VerticalAlignment(VerticalAlignment::Stretch);

  image_.PointerPressed([this](winrt::Windows::Foundation::IInspectable const&,
                               Input::PointerRoutedEventArgs const& args) {
    const bool mouse = args.Pointer().PointerDeviceType() ==
                       winrt::Windows::Devices::Input::PointerDeviceType::Mouse;
    if (mouse) return;  // CoreWindow owns the mouse stream on Xbox.
    touched_ = true;
    OnPressed(args.Pointer().PointerId(),
              args.GetCurrentPoint(image_).Position(), mouse);
    image_.CapturePointer(args.Pointer());
  });
  image_.PointerMoved([this](winrt::Windows::Foundation::IInspectable const&,
                             Input::PointerRoutedEventArgs const& args) {
    const bool mouse = args.Pointer().PointerDeviceType() ==
                       winrt::Windows::Devices::Input::PointerDeviceType::Mouse;
    if (mouse) return;
    OnMoved(args.Pointer().PointerId(), args.GetCurrentPoint(image_).Position(),
            mouse);
  });
  image_.PointerReleased([this](winrt::Windows::Foundation::IInspectable const&,
                                Input::PointerRoutedEventArgs const& args) {
    const bool mouse = args.Pointer().PointerDeviceType() ==
                       winrt::Windows::Devices::Input::PointerDeviceType::Mouse;
    if (mouse) return;
    OnReleased(args.Pointer().PointerId(),
               args.GetCurrentPoint(image_).Position(), mouse);
    image_.ReleasePointerCapture(args.Pointer());
  });
  image_.PointerCaptureLost(
      [this](winrt::Windows::Foundation::IInspectable const&,
             Input::PointerRoutedEventArgs const& args) {
        if (args.Pointer().PointerDeviceType() !=
            winrt::Windows::Devices::Input::PointerDeviceType::Mouse) {
          OnCaptureLost(args.Pointer().PointerId(), false);
        }
      });

  // On the hardware path the picture is the panel, not the image -- the image
  // never gets a source, so it has no size and no taps land on it. The panel
  // takes the same gestures; ToFrame knows which one is showing.
  if (panel_) {
    panel_.PointerPressed([this](winrt::Windows::Foundation::IInspectable const&,
                                 Input::PointerRoutedEventArgs const& args) {
      const bool mouse = args.Pointer().PointerDeviceType() ==
                         winrt::Windows::Devices::Input::PointerDeviceType::Mouse;
      if (mouse) return;
      touched_ = true;
      OnPressed(args.Pointer().PointerId(),
                args.GetCurrentPoint(panel_).Position(), mouse);
      panel_.CapturePointer(args.Pointer());
    });
    panel_.PointerMoved([this](winrt::Windows::Foundation::IInspectable const&,
                               Input::PointerRoutedEventArgs const& args) {
      const bool mouse = args.Pointer().PointerDeviceType() ==
                         winrt::Windows::Devices::Input::PointerDeviceType::Mouse;
      if (mouse) return;
      OnMoved(args.Pointer().PointerId(), args.GetCurrentPoint(panel_).Position(),
              mouse);
    });
    panel_.PointerReleased([this](winrt::Windows::Foundation::IInspectable const&,
                                  Input::PointerRoutedEventArgs const& args) {
      const bool mouse = args.Pointer().PointerDeviceType() ==
                         winrt::Windows::Devices::Input::PointerDeviceType::Mouse;
      if (mouse) return;
      OnReleased(args.Pointer().PointerId(),
                 args.GetCurrentPoint(panel_).Position(), mouse);
      panel_.ReleasePointerCapture(args.Pointer());
    });
    panel_.PointerCaptureLost(
        [this](winrt::Windows::Foundation::IInspectable const&,
               Input::PointerRoutedEventArgs const& args) {
          if (args.Pointer().PointerDeviceType() !=
              winrt::Windows::Devices::Input::PointerDeviceType::Mouse) {
            OnCaptureLost(args.Pointer().PointerId(), false);
          }
        });
  }


  WireKeyboard();
}

void EngineView::WireKeyboard() {
  // The keyboard types into this and nothing else. It is a real text control
  // because that is the only thing Windows will raise a keyboard for, and it
  // is invisible because the field the user is actually looking at is drawn by
  // Gecko, inside the picture.
  // Windows raises its keyboard for a focused text control and nothing else,
  // so there is one. It does no other work: it is the size of the content it
  // sits behind, because a control one pixel across is not something the
  // system treats as a place to type, and it is invisible because the field
  // the user is looking at is drawn by Gecko inside the picture.
  sink_ = TextBox();
  sink_.Opacity(0);
  sink_.HorizontalAlignment(HorizontalAlignment::Stretch);
  sink_.VerticalAlignment(VerticalAlignment::Stretch);
  // Nothing else is done to it. It was made non-hit-testable to stop taps in
  // the letterbox bands reaching it, but there are no bands any more -- the
  // window is the size of the room -- and the picture above it takes every
  // tap. That left an edit control the system had been told not to accept
  // input on, which is a candidate for why nothing typed arrives, so it is an
  // ordinary text box again.
  sink_.AcceptsReturn(false);
  sink_.IsSpellCheckEnabled(false);
  sink_.IsTextPredictionEnabled(false);
  // Keep the hidden text transport focused for a physical keyboard without
  // making programmatic focus summon Xbox's on-screen keyboard.
  sink_.PreventKeyboardDisplayOnProgrammaticFocus(true);
  sink_.ContextRequested([this](auto const&, auto const& args) {
    if (gamepadMode_) {
      args.Handled(true);
    }
  });

  // This is how the typing actually arrives. The on-screen keyboard of a phone
  // does not send characters to the window the way a physical one does: it
  // edits the focused text control directly, through the text services, and
  // the only sign of it is that the control's text changed. Listening for
  // characters on the window was the mistake -- the keyboard appeared, the
  // sink held focus, and nothing was ever delivered to listen for.
  //
  // So whatever lands here is passed on and the sink is emptied again, which
  // keeps it from growing and keeps the next change a pure delta.
  sink_.TextChanged([this](winrt::Windows::Foundation::IInspectable const&,
                           Controls::TextChangedEventArgs const&) {
    if (clearing_) {
      return;
    }
    auto typed = sink_.Text();
    if (typed.empty()) {
      return;
    }
    if (text_ && typing_) {
      text_(reinterpret_cast<const uint16_t*>(typed.c_str()),
            static_cast<int32_t>(typed.size()));
    }
    clearing_ = true;
    sink_.Text(L"");
    clearing_ = false;
  });

  // There is no second way in. Characters were also being taken from the
  // window, kept on the grounds that a hardware keyboard would need it and
  // that it cost nothing -- both wrong. It cost every letter twice, because
  // the on-screen keyboard raises CharacterReceived as well as editing the
  // control, and a hardware keyboard needs nothing special either: it types
  // into whatever holds focus, which is this same sink, and arrives as the
  // same change.
  auto window = winrt::Windows::UI::Core::CoreWindow::GetForCurrentThread();

  // Bridge-local flags.  They intentionally are not Gecko's enum values: the
  // DLL translates them, keeping this UWP host independent of Gecko headers.
  constexpr uint32_t kShift = 1u << 0;
  constexpr uint32_t kControl = 1u << 1;
  constexpr uint32_t kAlt = 1u << 2;
  constexpr uint32_t kMeta = 1u << 3;
  auto currentModifiers = [window, kShift, kControl, kAlt, kMeta]() {
    using winrt::Windows::System::VirtualKey;
    using winrt::Windows::UI::Core::CoreVirtualKeyStates;
    auto down = [&window](VirtualKey key) {
      return (static_cast<uint32_t>(window.GetKeyState(key)) &
              static_cast<uint32_t>(CoreVirtualKeyStates::Down)) != 0;
    };
    uint32_t result = 0;
    if (down(VirtualKey::Shift)) result |= kShift;
    if (down(VirtualKey::Control)) result |= kControl;
    if (down(VirtualKey::Menu)) result |= kAlt;
    if (down(VirtualKey::LeftWindows) || down(VirtualKey::RightWindows)) {
      result |= kMeta;
    }
    return result;
  };

  // CoreWindow forwards paste shortcuts to Gecko. Cancel only the native
  // TextBox paste for those chords, before the sink echoes the clipboard as
  // typed text. Touch/IME paste has no physical chord and still uses the sink.
  sink_.Paste([this](auto const&, auto const& args) {
    if (!key2_ || !typing_) return;
    using winrt::Windows::System::VirtualKey;
    using winrt::Windows::UI::Core::CoreVirtualKeyStates;
    auto current = winrt::Windows::UI::Core::CoreWindow::GetForCurrentThread();
    auto pressed = [&current](VirtualKey key) {
      return (current.GetKeyState(key) & CoreVirtualKeyStates::Down) ==
             CoreVirtualKeyStates::Down;
    };
    if ((pressed(VirtualKey::Control) && pressed(VirtualKey::V)) ||
        (pressed(VirtualKey::Shift) && pressed(VirtualKey::Insert))) {
      args.Handled(true);
    }
  });

  auto isModifier = [](int32_t code) {
    return code == 16 || code == 17 || code == 18 || code == 91 || code == 92;
  };
  auto isNonText = [](int32_t code) {
    switch (code) {
      case 8:   // Back
      case 9:   // Tab
      case 13:  // Enter
      case 27:  // Escape
      case 33:  // PageUp
      case 34:  // PageDown
      case 35:  // End
      case 36:  // Home
      case 37:  // Left
      case 38:  // Up
      case 39:  // Right
      case 40:  // Down
      case 45:  // Insert
      case 46:  // Delete
        return true;
      default:
        return code >= 112 && code <= 135;  // F1--F24
    }
  };

  window.KeyDown([this, currentModifiers, isModifier, isNonText, kControl, kAlt,
                  kMeta](winrt::Windows::UI::Core::CoreWindow const&,
                         winrt::Windows::UI::Core::KeyEventArgs const& args) {
    if (gGamepadHelpShowing) return;
    if (HandleGamepadKey(args.VirtualKey())) {
      args.Handled(true);
      return;
    }
    const int32_t code = static_cast<int32_t>(args.VirtualKey());
    if (code == 27 && pointerLocked_ && exit_pointer_lock_) {
      // Pointer lock consumes its own Escape. Do not let the same keystroke
      // also leave DOM fullscreen; a later Escape will do that normally.
      pointerLocked_ = false;
      exit_pointer_lock_();
      args.Handled(true);
      return;
    }
    if (!key2_ && !key_) {
      return;
    }
    const uint32_t mods = currentModifiers();

    // When a Gecko edit field is focused, printable text comes through the
    // TextBox's TextChanged event (including IME input).  Everything else is
    // physical keyboard input.  Outside an edit field all keys must go to
    // Gecko so games and pages receive WASD, Escape, etc.  Modified keys are
    // sent physically even in an edit field so Ctrl+A/C/V and browser
    // shortcuts do not get consumed by the invisible TextBox.
    const bool modified = (mods & (kControl | kAlt | kMeta)) != 0;
    const bool send = !typing_ || modified || isModifier(code) ||
                      isNonText(code);
    if (!send) {
      return;
    }

    if (key2_) {
      key2_(1, code, mods, args.KeyStatus().WasKeyDown ? 1 : 0);
      if (code >= 0 && code < static_cast<int32_t>(forwardedKeys_.size())) {
        forwardedKeys_[code] = true;
      }
    } else if (isNonText(code)) {
      // Compatibility with an engine from before the versioned bridge.
      key_(code);
    } else {
      return;
    }
    args.Handled(true);
  });

  window.KeyUp([this, currentModifiers](winrt::Windows::UI::Core::CoreWindow const&,
                                         winrt::Windows::UI::Core::KeyEventArgs const& args) {
    if (gGamepadHelpShowing) return;
    if (HandleGamepadKey(args.VirtualKey())) {
      args.Handled(true);
      return;
    }
    if (!key2_) {
      return;
    }
    const int32_t code = static_cast<int32_t>(args.VirtualKey());
    if (code < 0 || code >= static_cast<int32_t>(forwardedKeys_.size()) ||
        !forwardedKeys_[code]) {
      return;
    }
    forwardedKeys_[code] = false;
    key2_(0, code, currentModifiers(), 0);
    args.Handled(true);
  });

  // A dialog or a menu here has no title bar -- a headless window has no frame
  // for the system to draw one in -- so there is nothing on it to press to
  // close it. The About window could be opened and then never dismissed. The
  // phone's back button does it instead, as Escape, which is what closes a
  // dialog or a menu in Firefox.
  //
  // Only while something is actually open. Swallowing back the rest of the
  // time would take away the way out of the app.
  auto navigation =
      winrt::Windows::UI::Core::SystemNavigationManager::GetForCurrentView();
  navigation.BackRequested(
      [this](winrt::Windows::Foundation::IInspectable const&,
             winrt::Windows::UI::Core::BackRequestedEventArgs const& args) {
        if (gamepadMode_) {
          args.Handled(true);
          return;
        }
        if (!key_ || !overlay_ || overlay_() != 1) {
          return;
        }
        key_(27);  // Escape
        args.Handled(true);
      });

  // The keyboard takes the bottom of the screen away. Telling the engine makes
  // it lay the window out in what is left, so the field being typed into is
  // not underneath it.
  // The keyboard takes the bottom of the screen, so the room loses its bottom:
  // the container is made shorter and everything else follows from that. The
  // window was being resized directly before, which left the container at full
  // height with a shorter frame centred inside it -- a band of empty across
  // the top about a fifth of the screen deep, which is the other half of the
  // 878 pixels the keyboard took.
  //
  // A margin is in view pixels and so is the occluded rectangle, so no scale
  // comes into this at all.
  auto pane = InputPane::GetForCurrentView();
  pane.Showing([this](InputPane const&,
                      winrt::Windows::UI::ViewManagement::
                          InputPaneVisibilityEventArgs const& args) {
    if (!host_) {
      return;
    }
    const double covered = args.OccludedRect().Height;
    // The room is made smaller below, so the focused field is ours to keep in
    // view. Without this XAML also slid the whole app up to keep the sink --
    // which covers the page -- visible: the picture moved under the finger,
    // and on the way back the slide ran after the resize.
    args.EnsuredFocusedElementInView(true);
    Log::Write(L"view: keyboard covers " +
               std::to_wstring(static_cast<int>(covered)) +
               L" view px, taking it off the bottom of the room");
    // Not from in here. This is the input pane's own Showing handler, and
    // changing a margin inside it makes XAML lay the tree out again while the
    // pane is still animating itself into place. It is the last thing we do
    // from inside a system event handler, and it is the last thing in the log
    // before every one of these crashes. The work is posted instead.
    PostToUi([this, covered]() { host_.Margin(Thickness{0, 0, 0, covered}); });
  });
  pane.Hiding([this](InputPane const&,
                     winrt::Windows::UI::ViewManagement::
                         InputPaneVisibilityEventArgs const& args) {
    args.EnsuredFocusedElementInView(true);
    if (!host_) {
      return;
    }
    Log::Write(L"view: keyboard gone, the room is whole again");
    PostToUi([this]() { host_.Margin(Thickness{0, 0, 0, 0}); });
  });
}

void EngineView::ArmBridge() {
  if (bridgeArmed_) {
    return;
  }
  const ULONGLONG now = ::GetTickCount64();
  if (lastBridgeAttempt_ && now - lastBridgeAttempt_ < 1000) {
    return;
  }
  lastBridgeAttempt_ = now;
  HMODULE xul = ::GetModuleHandleW(L"xul.dll");
  if (!xul) {
    return;
  }
  if (xboxGamepad_) {
    using SetCaptureBroker = void (*)(HRESULT (*)(void**));
    if (auto setCaptureBroker = reinterpret_cast<SetCaptureBroker>(
            ::GetProcAddress(xul, "gecko_w10m_set_capture_broker"))) {
      setCaptureBroker(&UwpDefaultCaptureClient);
    }
  }
  if (!set_bridge_) {
    set_bridge_ = reinterpret_cast<SetBridgeSinkFn>(
        ::GetProcAddress(xul, "gecko_w10m_set_bridge_sink"));
    bridge_reply_ = reinterpret_cast<BridgeReplyFn>(
        ::GetProcAddress(xul, "gecko_w10m_bridge_reply"));
  }
  if (!set_bridge_ || !bridge_reply_) {
    return;
  }
  DrmBridge::SetReply(bridge_reply_);
  if (set_bridge_(&DrmBridge::OnMessage) == 1) {
    bridgeArmed_ = true;
    Log::Write(L"bridge: the shell is listening for chrome");
  }
}

bool EngineView::Resolve() {
  ArmBridge();
  if (copy_) {
    return true;
  }
  // The engine starts on its own thread and may not be up yet, so this is
  // retried rather than done once. LoadPackagedLibrary on an already-loaded
  // module just returns it; it is also the only load an app container allows.
  // Once a second at most. This is called from the render callback, so at
  // display rate it was asking the loader for a module sixty times a second
  // for the whole of startup -- while the engine thread was inside the loader
  // lock bringing xul.dll up.
  const ULONGLONG now = ::GetTickCount64();
  if (lastResolveAttempt_ && now - lastResolveAttempt_ < 1000) {
    return false;
  }
  lastResolveAttempt_ = now;

  HMODULE xul = ::LoadPackagedLibrary(L"xul.dll", 0);
  if (!xul) {
    return false;
  }
  gecko_w10m::client::SyncMemoryPressure();
  copy_ = reinterpret_cast<CopyFn>(::GetProcAddress(xul, "gecko_w10m_frame_copy"));
  if (!gClipboardBrokerInstalled) {
    using SetClipboardBrokerFn = void (*)(const ClipboardBroker*);
    auto setClipboardBroker = reinterpret_cast<SetClipboardBrokerFn>(
        ::GetProcAddress(xul, "gecko_w10m_set_clipboard_broker"));
    if (setClipboardBroker) {
      setClipboardBroker(&gClipboardBroker);
      using SetImageBrokerFn =
          void (*)(decltype(&WriteClipboardImage), decltype(&ReadClipboardImage));
      auto setImageBroker = reinterpret_cast<SetImageBrokerFn>(
          ::GetProcAddress(xul, "gecko_w10m_set_clipboard_image_broker"));
      if (setImageBroker) {
        setImageBroker(&WriteClipboardImage, &ReadClipboardImage);
      }
      gClipboardBrokerInstalled = true;
      Log::Write(L"clipboard: Gecko headless clipboard connected to the system");
    } else {
      Log::Write(L"clipboard: engine has no system clipboard bridge");
    }
  }
  mouse_ =
      reinterpret_cast<MouseFn>(::GetProcAddress(xul, "gecko_w10m_input_mouse"));
  mouseButton_ = reinterpret_cast<MouseButtonFn>(
      ::GetProcAddress(xul, "gecko_w10m_input_mouse2"));
  mouseDelta_ = reinterpret_cast<MouseDeltaFn>(
      ::GetProcAddress(xul, "gecko_w10m_input_mouse_delta"));
  exit_pointer_lock_ = reinterpret_cast<ExitPointerLockFn>(
      ::GetProcAddress(xul, "gecko_w10m_exit_pointer_lock"));
  wheel_ =
      reinterpret_cast<WheelFn>(::GetProcAddress(xul, "gecko_w10m_input_wheel"));
  if (xboxGamepad_) {
    gamepadState_ = reinterpret_cast<GamepadStateFn>(
        ::GetProcAddress(xul, "gecko_w10m_xbox_gamepad_state"));
    gamepadHelpRequests_ = reinterpret_cast<decltype(gamepadHelpRequests_)>(
        ::GetProcAddress(xul, "gecko_w10m_gamepad_help_requests"));
    gamepadPromptRequests_ = reinterpret_cast<decltype(gamepadPromptRequests_)>(
        ::GetProcAddress(xul, "gecko_w10m_gamepad_prompt_requests"));
    if (!gamepadState_) {
      Log::Write(L"gamepad: Game Controls requires an updated Gecko runtime");
    }
  }
  wanted_ = reinterpret_cast<WantedFn>(
      ::GetProcAddress(xul, "gecko_w10m_text_input_wanted"));
  text_state_ = reinterpret_cast<TextStateFn>(
      ::GetProcAddress(xul, "gecko_w10m_text_input_state"));
  overlay_ = reinterpret_cast<OverlayFn>(
      ::GetProcAddress(xul, "gecko_w10m_overlay_open"));
  text_ = reinterpret_cast<TextFn>(::GetProcAddress(xul, "gecko_w10m_input_text"));
  key_ = reinterpret_cast<KeyFn>(::GetProcAddress(xul, "gecko_w10m_input_key"));
  key2_ = reinterpret_cast<Key2Fn>(
      ::GetProcAddress(xul, "gecko_w10m_input_key2"));
  resize_ =
      reinterpret_cast<ResizeFn>(::GetProcAddress(xul, "gecko_w10m_resize"));
  touch_ = reinterpret_cast<TouchFn>(::GetProcAddress(xul, "gecko_w10m_input_touch"));
  screen_fn_ =
      reinterpret_cast<ScreenFn>(::GetProcAddress(xul, "gecko_w10m_set_screen"));
  dpi_fn_ = reinterpret_cast<DpiFn>(::GetProcAddress(xul, "gecko_w10m_set_dpi"));
  open_url_ =
      reinterpret_cast<OpenUrlFn>(::GetProcAddress(xul, "gecko_w10m_open_url"));
  if (!set_launcher_) {
    set_launcher_ = reinterpret_cast<SetLauncherFn>(
        ::GetProcAddress(xul, "gecko_w10m_set_uri_launcher"));
    if (set_launcher_) {
      set_launcher_(&LaunchSystemUri);
      Log::Write(L"open: the engine can now hand system URIs to the shell");
    }
  }
  if (!set_fullscreen_) {
    set_fullscreen_ = reinterpret_cast<SetFullscreenSinkFn>(
        ::GetProcAddress(xul, "gecko_w10m_set_fullscreen_sink"));
    if (set_fullscreen_) {
      set_fullscreen_(&FullscreenChanged);
      Log::Write(L"view: the engine can now ask for the whole screen");
    }
  }
  if (!set_pointer_lock_) {
    set_pointer_lock_ = reinterpret_cast<SetPointerLockSinkFn>(
        ::GetProcAddress(xul, "gecko_w10m_set_pointer_lock_sink"));
    if (set_pointer_lock_) {
      set_pointer_lock_(&PointerLockChanged);
      Log::Write(L"pointer-lock: engine connected to relative mouse input");
    }
  }
  if (!set_cursor_) {
    set_cursor_ = reinterpret_cast<SetCursorSinkFn>(
        ::GetProcAddress(xul, "gecko_w10m_set_cursor_sink"));
    if (set_cursor_) {
      set_cursor_(&CursorChanged);
      Log::Write(L"cursor: Gecko CSS cursor connected to the UWP pointer");
    }
  }
  if (!set_file_picker_) {
    set_file_picker_ = reinterpret_cast<SetFilePickerSinkFn>(
        ::GetProcAddress(xul, "gecko_w10m_set_file_picker_sink"));
    if (set_file_picker_) {
      set_file_picker_(&PickFile);
      Log::Write(L"file picker: engine connected to the UWP broker");
    }
  }
  if (!set_download_directory_) {
    set_download_directory_ = reinterpret_cast<SetDownloadDirectoryFn>(
        ::GetProcAddress(xul, "gecko_w10m_set_download_directory"));
    if (set_download_directory_) {
      DownloadBroker::SetDirectoryChangedSink(set_download_directory_);
      Log::Write(L"download: direct authorized folder connected to Gecko");
    }
  }
  if (!set_file_broker_) {
    set_file_broker_ = reinterpret_cast<SetFileBrokerFn>(
        ::GetProcAddress(xul, "gecko_w10m_set_file_broker"));
    if (set_file_broker_) {
      static const FileBroker broker{
          &DownloadBroker::OpenAuthorizedFile,
          &DownloadBroker::AuthorizedFileExists,
          &DownloadBroker::StatAuthorizedFile,
          &DownloadBroker::MoveAuthorizedFile,
          &DownloadBroker::RemoveAuthorizedFile};
      set_file_broker_(&broker);
      Log::Write(L"download: Gecko file operations connected to UWP broker");
    }
  }
  if (!set_video_layer_ && video_panel_) {
    set_video_layer_ = reinterpret_cast<SetVideoLayerSinkFn>(
        ::GetProcAddress(xul, "gecko_w10m_set_video_layer_sink"));
    if (set_video_layer_) {
      gVideoAck.store(reinterpret_cast<void (*)(uint32_t)>(
          ::GetProcAddress(xul, "gecko_w10m_video_layer_ack")));
      gVideoRotation.store(reinterpret_cast<void (*)(int32_t)>(
          ::GetProcAddress(xul, "gecko_w10m_video_layer_rotation")));
      // The display's turn now and whenever the phone is turned; asked on
      // the UI thread, which DisplayInformation belongs to.
      if (gUiDispatcher) {
        gUiDispatcher.RunAsync(
            winrt::Windows::UI::Core::CoreDispatcherPriority::Normal, [] {
              TellVideoRotation();
              try {
                winrt::Windows::Graphics::Display::DisplayInformation::
                    GetForCurrentView()
                        .OrientationChanged([](auto const&, auto const&) {
                          TellVideoRotation();
                        });
              } catch (...) {
              }
            });
      }
      static const VideoLayerSink sink{&VideoLayerAttach, &VideoLayerPlace,
                                       &VideoLayerShow, &VideoLayerStack};
      set_video_layer_(&sink);
      Log::Write(L"view: a playing video can go to the display as an overlay");
    }
  }
  if (screen_fn_ && screenWidth_ > 0) {
    screen_fn_(screenWidth_, screenHeight_);
  }
  if (dpi_fn_ && dpi_ > 0) {
    dpi_fn_(dpi_);
  }
  Log::Write(std::wstring(L"view: touch entry point ") +
             (touch_ ? L"found -- fingers go to APZ" : L"MISSING -- taps and wheel"));
  Log::Write(std::wstring(L"view: extended mouse entry point ") +
             (mouseButton_ ? L"found" : L"MISSING -- left button only"));
  panel_fn_ =
      reinterpret_cast<PanelFn>(::GetProcAddress(xul, "gecko_w10m_set_panel"));
  // The other road to the panel: phones whose GPU stops at feature level 9_3
  // run software WebRender and composite it with D3D11, which presents to the
  // panel from xul rather than from ANGLE -- so ANGLE's note never comes.
  panel_presenting_fn_ = reinterpret_cast<PanelPresentingFn>(
      ::GetProcAddress(xul, "gecko_w10m_panel_presenting"));
  // The size goes to ANGLE rather than to the engine: ANGLE needs it on its
  // render thread, where XAML cannot be asked for anything, and xul cannot
  // pass it on because xul does not link against ANGLE -- EGL loads it at run
  // time. It may not be loaded yet, so this is retried like the rest.
  if (!panel_size_fn_) {
    if (HMODULE gles = ::LoadPackagedLibrary(L"libGLESv2.dll", 0)) {
      panel_size_fn_ = reinterpret_cast<PanelSizeFn>(
          ::GetProcAddress(gles, "angle_uwp_set_panel_size"));
      panel_scale_fn_ = reinterpret_cast<PanelScaleFn>(
          ::GetProcAddress(gles, "angle_uwp_set_panel_scale"));
      // And somewhere for it to say what it did. Its notes cannot go where
      // Gecko's do -- those live in xul, which ANGLE is not linked against --
      // so they come here, which is also where the crash trace lands, so the
      // two can be read against each other.
      auto install = reinterpret_cast<AngleLogFn>(
          ::GetProcAddress(gles, "angle_uwp_set_logger"));
      Log::Write(std::wstring(L"view: ANGLE size entry point ") +
                 (panel_size_fn_ ? L"found" : L"MISSING") +
                 L", logging entry point " + (install ? L"found" : L"MISSING"));
      // The mode goes in before the logger, so that ANGLE's own note about it
      // is the first thing it says once it can be heard.
      if (auto setMode = reinterpret_cast<AngleModeFn>(
              ::GetProcAddress(gles, "angle_uwp_set_mode"))) {
        setMode(experimentMode_);
      } else {
        Log::Write(L"view: ANGLE has no mode entry point -- an old engine");
      }
      if (install) {
        install([](const char* text) {
          if (!text) {
            return;
          }
          // ANGLE announcing that the panel has the swap chain is the only
          // notice the shell gets that frames have stopped coming through
          // memory. Nothing else changes: gecko_w10m_frame_copy simply stops
          // answering, which is indistinguishable from an engine that has not
          // drawn yet -- and the splash waits for a copied frame, so it would
          // have covered a working GPU path for ever.
          if (strstr(text, "took the swap chain")) {
            g_panelPresenting.store(true);
          } else if (!Log::Verbose() && !strstr(text, "diag: dxgi-pacing ") &&
                     !strstr(text, "fail") &&
                     !strstr(text, "FAIL") && !strstr(text, "error") &&
                     !strstr(text, "lost") && !strstr(text, "reset") &&
                     !strstr(text, "resized")) {
            // Quiet logs: ANGLE reports every texture and program it makes,
            // dozens a second while a page draws. Only trouble gets through.
            return;
          }
          std::wstring wide;
          wide.reserve(strlen(text));
          for (const char* p = text; *p; ++p) {
            wide.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*p)));
          }
          Log::Write(wide);
        });
      }
    }
  }
  if (copy_ && !reported_) {
    reported_ = true;
    Log::Write(L"view: engine frame buffer found");
  }
  return copy_ != nullptr;
}

void EngineView::EnsureBitmap(int32_t width, int32_t height) {
  if (bitmap_ && width_ == width && height_ == height) {
    return;
  }
  width_ = width;
  height_ = height;
  bitmap_ = WriteableBitmap(width, height);
  image_.Source(bitmap_);
  Log::Write(L"view: frame size " + std::to_wstring(width) + L"x" +
             std::to_wstring(height));
}

void EngineView::WatchRoom(
    winrt::Windows::UI::Xaml::FrameworkElement const& host) {
  // The room has to be measured on whatever holds the picture, never on the
  // picture. A stretched Image reports the size of what it drew, not of the
  // space it was given, so measuring it fed the frame's own size back to the
  // engine: the engine resized, the picture resized to match, and the two
  // chased each other down -- 1440, 1393, 1298, 810 -- with the log saying
  // "room is now" each time. The container's size is a fact about the screen
  // and does not move when the frame does.
  host_ = host;
  host_.SizeChanged([this](winrt::Windows::Foundation::IInspectable const&,
                           SizeChangedEventArgs const&) { PushSize(); });
  PushSize();
}

void EngineView::PostToUi(std::function<void()> work) {
  // Engine callbacks arrive on Gecko's main/compositor threads. Those threads
  // do not own a CoreWindow, so GetForCurrentThread() is null there. Always use
  // the dispatcher captured when EngineView was constructed on the XAML thread.
  if (!gUiDispatcher) {
    return;
  }
  gUiDispatcher.RunAsync(
      winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
      [work = std::move(work)]() { work(); });
}

void EngineView::GivePanelToEngine() {
  Resolve();
  if (!panel_ || fullWidth_ <= 0) {
    return;
  }
  if (panelWithheld_) {
    if (!panelGiven_) {
      panelGiven_ = true;
      Log::Write(L"view: the panel is WITHHELD from the engine this launch -- "
                 L"no EGL surface, no GPU frames, everything else as usual");
    }
    return;
  }
  if (panel_size_fn_) {
    panel_size_fn_(fullWidth_, fullHeight_);
  }
  if (panel_scale_fn_) {
    // The chain is in physical pixels; XAML would show them as logical ones,
    // scaled up by this, unless ANGLE undoes it on the chain.
    panel_scale_fn_(panel_.CompositionScaleX(), panel_.CompositionScaleY());
  }
  if (!panel_fn_) {
    return;
  }
  // The engine takes the panel as a bare COM pointer -- it is the shell that
  // knows it is XAML, and the engine only passes it on to ANGLE.
  auto inspectable = panel_.as<winrt::Windows::Foundation::IInspectable>();
  panel_fn_(winrt::get_abi(inspectable));
  if (!panelGiven_) {
    panelGiven_ = true;
    Log::Write(L"view: the engine has the panel, " +
               std::to_wstring(fullWidth_) + L"x" +
               std::to_wstring(fullHeight_) + L", size entry point " +
               std::wstring(panel_size_fn_ ? L"found" : L"missing"));
  }
}

void EngineView::PushSize() {
  if (!host_) {
    return;
  }
  int32_t width =
      static_cast<int32_t>(host_.ActualWidth() * rawPerView_ + 0.5);
  int32_t height =
      static_cast<int32_t>(host_.ActualHeight() * rawPerView_ + 0.5);
  // Xbox reports a smaller TV-safe XAML layout even though the CoreWindow and
  // SwapChainPanel cover the complete output. Rendering at the layout size is
  // what leaves the unpainted strip at the right and bottom.
  if (usePhysicalScreenRoom_ && screenWidth_ > 0 && screenHeight_ > 0) {
    width = screenWidth_;
    height = screenHeight_;
  }
  if (width <= 0 || height <= 0) {
    return;
  }

  // Giving the panel to ANGLE is independent of a resize. On the initial
  // layout these dimensions usually equal the values captured from the window
  // in the constructor; returning first left EGL with no panel until the user
  // physically resized the window.
  GivePanelToEngine();

  if (sizeSent_ && width == fullWidth_ && height == fullHeight_) {
    return;
  }
  fullWidth_ = width;
  fullHeight_ = height;

  // The panel goes first and goes every time. ANGLE needs its size on the
  // render thread, where XAML cannot be asked for anything, and it needs the
  // panel itself before EGL makes a surface -- which is early, so this cannot
  // wait for a resize that may never come.
  if (!resize_) {
    return;
  }
  Log::Write(L"view: room is now " + std::to_wstring(width) + L"x" +
             std::to_wstring(height) + L", telling the engine");
  resize_(width, height);
  sizeSent_ = true;
}

void EngineView::ApplyInputKind(int32_t kind) {
  if (kind == sinkKind_) {
    return;
  }
  sinkKind_ = kind;
  using winrt::Windows::UI::Xaml::Input::InputScope;
  using winrt::Windows::UI::Xaml::Input::InputScopeName;
  using winrt::Windows::UI::Xaml::Input::InputScopeNameValue;
  InputScopeNameValue value = InputScopeNameValue::Default;
  const wchar_t* name = L"text";
  switch (kind) {
    case 1: value = InputScopeNameValue::Password; name = L"password"; break;
    case 2: value = InputScopeNameValue::EmailSmtpAddress; name = L"e-mail"; break;
    case 3: value = InputScopeNameValue::Url; name = L"URL"; break;
    case 4: value = InputScopeNameValue::TelephoneNumber; name = L"telephone"; break;
    case 5: value = InputScopeNameValue::Number; name = L"number"; break;
    case 6: value = InputScopeNameValue::Search; name = L"search"; break;
    default: break;
  }
  InputScope scope;
  InputScopeName scopeName;
  scopeName.NameValue(value);
  scope.Names().Append(scopeName);
  sink_.InputScope(scope);
  Log::Write(std::wstring(L"view: the field is ") + name +
             L", the keyboard follows");
}

void EngineView::FollowTextInput() {
  if (!wanted_) {
    return;
  }
  const bool wants = wanted_() == 1;
  const uint32_t state = text_state_ ? text_state_() : 0;
  const uint32_t serial = state >> 8;
  // A field newly focused, or tapped while it has the focus, is someone about
  // to type -- even when the engine wanted text all along and the keyboard was
  // put away. Before this the keyboard only came up when "wanted" changed, so
  // a field tapped a second time after the keyboard was dismissed got none.
  const bool again = wants && (serial != lastTextSerial_ || forceKeyboard_);
  forceKeyboard_ = false;
  if (wants == typing_ && !again) {
    return;
  }
  lastTextSerial_ = serial;
  typing_ = wants;

  auto pane = InputPane::GetForCurrentView();
  if (wants) {
    bool controllerConnected = false;
    try {
      controllerConnected =
          winrt::Windows::Gaming::Input::Gamepad::Gamepads().Size() != 0 ||
          winrt::Windows::Gaming::Input::RawGameController::RawGameControllers()
                  .Size() != 0;
    } catch (...) {
      // Input enumeration is advisory. If it is unavailable, retain the
      // physical-keyboard behavior and do not summon the on-screen keyboard.
    }
    // Not before the screen has been touched. Firefox puts the caret in the
    // address bar as it starts, so the keyboard came up on its own every
    // launch -- which no phone browser should do, and which is also the one
    // event present in every crash there has been. Waiting for a real touch
    // makes the launch behave and makes the experiment: if the browser lives
    // when the keyboard never appears, the keyboard is the trigger, and we
    // will at last see whether the GPU path draws anything.
    // A connected controller is different: selecting a field with it is an
    // explicit request to type even though no pointer touch occurred.
    if (!touched_ && !controllerConnected) {
      typing_ = false;  // ask again once there has been a touch
      declinedUntilTouch_ = true;
      if (!saidWaiting_) {
        saidWaiting_ = true;
        Log::Write(L"view: the engine wants text, but nothing has been touched "
                   L"yet -- not raising the keyboard");
      }
      return;
    }
    ApplyInputKind(static_cast<int32_t>(state & 0xff));
    const bool focused = sink_.Focus(FocusState::Programmatic);
    if (controllerConnected) {
      const bool shown = pane.TryShow();
      Log::Write(L"view: engine asked for text input with a controller, sink " +
                 std::wstring(focused ? L"focused" : L"refused") +
                 L", on-screen keyboard " +
                 std::wstring(shown ? L"shown" : L"refused"));
    } else {
      Log::Write(L"view: engine asked for text input, physical-keyboard sink " +
                 std::wstring(focused ? L"focused" : L"refused") +
                 L"; on-screen keyboard suppressed");
    }
  } else {
    Log::Write(L"view: engine no longer wants text input");
    pane.TryHide();
    // TryHide does not always come back as a Hiding event; check for real a
    // moment later.
    PostToUi([this]() { SyncKeyboardMargin(); });
  }
}

// Gecko calls this from its main thread; Launcher wants the UI thread, so
// the work is posted to the dispatcher captured when the view was built.
int32_t EngineView::PickFile(int32_t mode, const char* title,
                             const char* defaultName, const char* extensions,
                             char* result, int32_t resultCapacity) {
  return DownloadBroker::PickFile(mode, title, defaultName, extensions, result,
                                  resultCapacity);
}

void EngineView::LaunchSystemUri(const char* utf8) {
  if (!utf8 || !*utf8 || !gUiDispatcher) {
    return;
  }
  const int size =
      ::MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
  if (size <= 1) {
    return;
  }
  std::wstring wide(static_cast<size_t>(size) - 1, L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wide.data(), size);

  gUiDispatcher.RunAsync(
      winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
      [wide]() {
        try {
          winrt::Windows::Foundation::Uri uri(winrt::hstring{wide});
          winrt::Windows::System::Launcher::LaunchUriAsync(uri);
          Log::Write(L"open: requested a system URI");
        } catch (winrt::hresult_error const& error) {
          Log::Write(L"open: the system refused a URI",
                     std::wstring(error.message()));
        }
      });
}

void EngineView::VideoLayerAttach(void* surface) {
  if (!gUiDispatcher) {
    return;
  }
  gUiDispatcher.RunAsync(
      winrt::Windows::UI::Core::CoreDispatcherPriority::High, [surface]() {
        if (!gVideoPanel) {
          return;
        }
        winrt::com_ptr<ISwapChainPanelNative2> native2;
        HRESULT hr = winrt::get_unknown(gVideoPanel)
                         ->QueryInterface(__uuidof(ISwapChainPanelNative2),
                                          native2.put_void());
        if (SUCCEEDED(hr)) {
          hr = native2->SetSwapChainHandle(static_cast<HANDLE>(surface));
        }
        Log::Write(std::wstring(L"video layer: the panel ") +
                   (SUCCEEDED(hr) ? (surface ? L"took the video's surface"
                                             : L"let the video's surface go")
                                  : L"REFUSED the video's surface"));
      });
}

void EngineView::VideoLayerPlace(uint32_t generation, int32_t x, int32_t y,
                                 int32_t width, int32_t height, int32_t clipX,
                                 int32_t clipY, int32_t clipWidth,
                                 int32_t clipHeight, int32_t chainWidth,
                                 int32_t chainHeight, int32_t rotation) {
  if (!gUiDispatcher || width <= 0 || height <= 0 || chainWidth <= 0 ||
      chainHeight <= 0) {
    return;
  }
  gUiDispatcher.RunAsync(
      winrt::Windows::UI::Core::CoreDispatcherPriority::High,
      [=]() {
        if (!gVideoPanel) {
          return;
        }
        const double raw = gRawPerView > 0 ? gRawPerView : 1.0;
        if (!gVideoPlacement.above) {
          gVideoPanel.Width(chainWidth);
          gVideoPanel.Height(chainHeight);
        }
        VideoPlacement& placement = gVideoPlacement;
        placement.x = x;
        placement.y = y;
        placement.width = width;
        placement.height = height;
        placement.clipX = clipX;
        placement.clipY = clipY;
        placement.clipWidth = clipWidth;
        placement.clipHeight = clipHeight;
        placement.chainWidth = chainWidth;
        placement.chainHeight = chainHeight;
        placement.rotation = rotation;
        CompositeTransform transform = VideoTransform();
        gVideoPanel.RenderTransform(transform);
        const double scaleX = transform.ScaleX();
        const double scaleY = transform.ScaleY();
        const bool whole = !ApplyVideoClip(transform);
        static int sPlacementNotes = 0;
        if (sPlacementNotes < 40) {
          ++sPlacementNotes;
          Log::Write(L"video layer: placed " + std::to_wstring(generation) +
                     L" -- chain " + std::to_wstring(chainWidth) + L"x" +
                     std::to_wstring(chainHeight) + L" scaled " +
                     std::to_wstring(scaleX) + L"x" + std::to_wstring(scaleY) +
                     L" at " + std::to_wstring(x / raw) + L"," +
                     std::to_wstring(y / raw) + L" view px, turned back " +
                     std::to_wstring((360 - rotation) % 360) +
                     (whole ? L", no clip" : L", clipped"));
        }
        if (auto ack = gVideoAck.load()) {
          ack(generation);
        }
      });
}

void EngineView::VideoLayerStack(int32_t above, int32_t trimTop,
                                 int32_t trimBottom, int32_t trimLeft,
                                 int32_t trimRight) {
  if (!gUiDispatcher) {
    return;
  }
  gUiDispatcher.RunAsync(
      winrt::Windows::UI::Core::CoreDispatcherPriority::High,
      [above, trimTop, trimBottom, trimLeft, trimRight]() {
        // The display scans the video out as a hardware overlay only while
        // its panel lies above the browser's (build 132's test); the engine
        // asks for that while nothing of the page is in front of the video
        // but a band along an edge (a player's progress bar), which is left
        // out of the panel so it shows, and for under the browser again as
        // soon as more is.
        if (gVideoPanel) {
          VideoPlacement& p = gVideoPlacement;
          p.trimTop = above ? trimTop : 0;
          p.trimBottom = above ? trimBottom : 0;
          p.trimLeft = above ? trimLeft : 0;
          p.trimRight = above ? trimRight : 0;
          ApplyVideoClip();
          StackVideoPanel(above != 0);
        }
      });
}

void EngineView::VideoLayerShow(int32_t visible) {
  if (!gUiDispatcher) {
    return;
  }
  gUiDispatcher.RunAsync(
      winrt::Windows::UI::Core::CoreDispatcherPriority::High, [visible]() {
        if (gVideoPanel) {
          gVideoPanel.Visibility(visible ? Visibility::Visible
                                         : Visibility::Collapsed);
          Log::Write(visible ? L"video layer: shown" : L"video layer: hidden");
        }
      });
}

void EngineView::FullscreenChanged(int32_t on) {
  if (!gUiDispatcher) {
    return;
  }
  const bool wanted = on != 0;
  gUiDispatcher.RunAsync(
      winrt::Windows::UI::Core::CoreDispatcherPriority::Normal, [wanted]() {
        // Both bars go. The engine has already resized its window to the whole
        // display by the time this runs -- that is the point of doing it in
        // this order -- so what happens here only catches the screen up with a
        // window that is already the right size, and the page is never handed
        // a resize it has to answer.
        try {
          if (ApiInformation::IsTypePresent(
                  L"Windows.UI.ViewManagement.StatusBar")) {
            auto status = StatusBar::GetForCurrentView();
            if (wanted) {
              status.HideAsync();
            } else {
              status.ShowAsync();
            }
          }
        } catch (winrt::hresult_error const& error) {
          Log::Write(L"fullscreen: the status bar would not move",
                     std::wstring(error.message()));
        }
        try {
          auto view = winrt::Windows::UI::ViewManagement::ApplicationView::
              GetForCurrentView();
          if (wanted) {
            // Standard overlay mode is what makes the navigation bar hide
            // itself and come back on a swipe -- as an overlay, over the
            // picture, without the window changing size underneath it. That is
            // what keeps a fullscreen player fullscreen while someone reaches
            // for the back button.
            try {
              view.FullScreenSystemOverlayMode(
                  winrt::Windows::UI::ViewManagement::
                      FullScreenSystemOverlayMode::Standard);
            } catch (winrt::hresult_error const&) {
            }
            const bool took = view.TryEnterFullScreenMode();
            Log::Write(took ? L"fullscreen: on, the whole screen is ours"
                            : L"fullscreen: on, but the view kept its bars");
          } else {
            view.ExitFullScreenMode();
            Log::Write(L"fullscreen: off");
          }
        } catch (winrt::hresult_error const& error) {
          Log::Write(L"fullscreen: the view refused",
                     std::wstring(error.message()));
        }
      });
}

void EngineView::PointerLockChanged(int32_t on) {
  PostToUi([on]() {
    auto* view = gActiveEngineView;
    if (!view) return;
    view->pointerLocked_ = on != 0;
    try {
      auto window = winrt::Windows::UI::Core::CoreWindow::GetForCurrentThread();
      if (on) {
        window.PointerCursor(nullptr);
      } else {
        using winrt::Windows::UI::Core::CoreCursor;
        using winrt::Windows::UI::Core::CoreCursorType;
        window.PointerCursor(CoreCursor(CoreCursorType::Arrow, 0));
      }
    } catch (...) {
    }
    Log::Write(on ? L"pointer-lock: host locked the mouse"
                  : L"pointer-lock: host released the mouse");
  });
}

void EngineView::CursorChanged(int32_t cursor) {
  PostToUi([cursor]() {
    using winrt::Windows::UI::Core::CoreCursor;
    using winrt::Windows::UI::Core::CoreCursorType;
    auto window = winrt::Windows::UI::Core::CoreWindow::GetForCurrentThread();
    if (!window) {
      return;
    }
    if (gActiveEngineView && gActiveEngineView->pointerLocked_) {
      window.PointerCursor(nullptr);
      return;
    }
    CoreCursorType type = CoreCursorType::Arrow;
    switch (cursor) {
      case 1: type = CoreCursorType::Wait; break;
      case 2:
      case 28: type = CoreCursorType::IBeam; break;
      case 3:
      case 15:
      case 16:
      case 17:
      case 19:
      case 20: type = CoreCursorType::Hand; break;
      case 4:
      case 5:
      case 26:
      case 32: type = CoreCursorType::SizeNorthSouth; break;
      case 6:
      case 7:
      case 25:
      case 33: type = CoreCursorType::SizeWestEast; break;
      case 8:
      case 9:
      case 31: type = CoreCursorType::SizeNorthwestSoutheast; break;
      case 10:
      case 11:
      case 30: type = CoreCursorType::SizeNortheastSouthwest; break;
      case 12: type = CoreCursorType::Cross; break;
      case 13:
      case 29: type = CoreCursorType::SizeAll; break;
      case 14: type = CoreCursorType::Help; break;
      case 24:
      case 27: type = CoreCursorType::UniversalNo; break;
      case 34:  // CSS cursor: none
        // Xbox needs the CoreWindow cursor for absolute mouse input.
        // Only the pointer-lock path above has a relative input stream.
        if (gXboxAbsolutePointer) {
          static bool reported = false;
          if (!reported) {
            reported = true;
            Log::Write(L"cursor: CSS none requested without pointer lock, keeping Xbox arrow");
          }
          break;
        }
        window.PointerCursor(nullptr);
        return;
      default: break;
    }
    window.PointerCursor(CoreCursor(type, 0));
  });
}

void EngineView::OpenUrl(std::wstring_view url) {
  if (url.empty()) {
    return;
  }
  const int size = ::WideCharToMultiByte(CP_UTF8, 0, url.data(),
                                         static_cast<int>(url.size()), nullptr,
                                         0, nullptr, nullptr);
  std::string utf8(size > 0 ? size : 0, '\0');
  if (size > 0) {
    ::WideCharToMultiByte(CP_UTF8, 0, url.data(), static_cast<int>(url.size()),
                          utf8.data(), size, nullptr, nullptr);
  }
  pendingUrl_ = std::move(utf8);
  lastOpenAttempt_ = 0;
}

void EngineView::SyncKeyboardMargin() {
  if (!host_) {
    return;
  }
  double covered = 0;
  try {
    auto pane = InputPane::GetForCurrentView();
    if (pane.Visible()) {
      covered = pane.OccludedRect().Height;
    }
  } catch (winrt::hresult_error const&) {
    covered = 0;
  }
  const auto current = host_.Margin();
  if (std::abs(current.Bottom - covered) < 0.5) {
    return;
  }
  Log::Write(L"view: keyboard margin was " +
             std::to_wstring(static_cast<int>(current.Bottom)) +
             L" view px, the keyboard actually covers " +
             std::to_wstring(static_cast<int>(covered)) + L" -- fixing the room");
  host_.Margin(Thickness{0, 0, 0, covered});
}

void EngineView::Tick() {
  // Counted before anything can return early: this is the proof that the UI
  // thread is still drawing, and the heartbeat reports it from a thread of its
  // own. A count that stops while the pulse goes on says the UI thread died
  // without the process.
  engine::NoteUiFrame();

  if (!g_panelPresenting.load() && panel_presenting_fn_ &&
      panel_presenting_fn_()) {
    Log::Write(L"view: the D3D11 compositor has the panel");
    g_panelPresenting.store(true);
  }

  // The hardware path presents on its own and never fills the buffer the
  // splash is waiting for, so the splash has to be told separately.
  if (g_panelPresenting.load() && firstFrame_) {
    auto handler = std::move(firstFrame_);
    firstFrame_ = nullptr;
    Log::Write(L"view: the GPU is presenting through the panel, splash down");
    handler();
  }

  if (!Resolve()) {
    return;
  }

  PollGamepad();

  // The engine commonly resolves after XAML's one and only initial
  // SizeChanged notification. Ensure the current room is sent once even when
  // its dimensions equal the values cached by the constructor.
  if (!sizeSent_) {
    PushSize();
  }

  // Resolve becomes successful after the initial XAML layout has already
  // completed. Hand the existing panel over immediately instead of waiting
  // for a SizeChanged event that may never occur.
  if (!panelGiven_) {
    GivePanelToEngine();
  }

  // A URL from outside waits here for a browser window to exist. The engine
  // answers 0 while it has none, so this simply keeps asking.
  if (!pendingUrl_.empty() && open_url_) {
    const unsigned long long now = ::GetTickCount64();
    if (!lastOpenAttempt_ || now - lastOpenAttempt_ >= 1000) {
      lastOpenAttempt_ = now;
      if (open_url_(pendingUrl_.c_str()) == 1) {
        Log::Write(L"open: the engine took the URL");
        pendingUrl_.clear();
      }
    }
  }
  // Taking focus and raising the keyboard are not things to do from in here.
  // This runs inside CompositionTarget::Rendering -- XAML's own render pass --
  // and Focus() and InputPane::TryShow() re-enter focus, layout and the input
  // host while the frame is still in flight. The crash lands about a second
  // after the keyboard appears, which is the wrong place to be clever.
  //
  // So the render pass only notices; the work is posted and happens on a
  // later turn of the message loop, when XAML is between frames.
  // declinedUntilTouch_ closes a hole this check had: when the keyboard is
  // held back, typing_ stays false while the engine goes on wanting text, so
  // the condition below stayed true and posted to the dispatcher on every
  // single frame -- sixty queued turns a second, for ever.
  if (tapKeyboardCheckAt_ && ::GetTickCount64() >= tapKeyboardCheckAt_) {
    // A tap a moment ago; if it left a field focused and no keyboard up,
    // the keyboard comes up now. The pause lets a tap elsewhere blur the field
    // first, so it does not flash up for a tap that moved the focus away.
    tapKeyboardCheckAt_ = 0;
    if (wanted_ && wanted_() == 1) {
      bool visible = false;
      try {
        visible = InputPane::GetForCurrentView().Visible();
      } catch (winrt::hresult_error const&) {
      }
      if (!visible) {
        forceKeyboard_ = true;
      }
    }
  }
  const bool newField = text_state_ && wanted_ && wanted_() == 1 &&
                        (text_state_() >> 8) != lastTextSerial_;
  if (wanted_ &&
      ((wanted_() == 1) != typing_ || newField || forceKeyboard_) &&
      !textInputPending_ && !(declinedUntilTouch_ && !touched_)) {
    textInputPending_ = true;
    PostToUi([this]() {
      textInputPending_ = false;
      FollowTextInput();
    });
  }

  // Once ANGLE presents into the SwapChainPanel there is no ordinary software
  // bitmap to update. Calling frame_copy anyway takes Gecko's compositor lock
  // from the XAML UI thread on every frame and can stall chrome-heavy pages.
  // Popup/menu widgets are separate headless windows, however, and are
  // composited into the software frame exposed by frame_copy. Keep that path
  // alive while an overlay is visible and for one final frame after it closes.
  // That final transparent frame erases the old menu from the Image above the
  // SwapChainPanel.
  const bool hasChromeOverlay = overlay_ && overlay_() == 1;
  if (g_panelPresenting.load()) {
    const bool overlayWasVisible = chromeOverlayVisible_;
    if (!hasChromeOverlay && !overlayWasVisible) {
      return;
    }

    // A full-size BGRA frame is several megabytes. Twenty updates a second is
    // enough for animated chrome popups and leaves the UI thread available for
    // their pointer events. Opening and closing are never throttled.
    const unsigned long long now = ::GetTickCount64();
    if (hasChromeOverlay && overlayWasVisible && lastChromeOverlayCopy_ &&
        now - lastChromeOverlayCopy_ < 50) {
      return;
    }
    chromeOverlayVisible_ = hasChromeOverlay;
    lastChromeOverlayCopy_ = now;
  }

  // Ask with the serial we last drew. An unchanged engine answers zero without
  // copying anything, so an idle page costs a lock and a comparison.
  // The engine is told the shape of the bitmap and answers with the shape of
  // the frame; it copies only when the two agree.
  int32_t width = width_;
  int32_t height = height_;
  uint64_t serial = seen_;

  if (!bitmap_) {
    // Nothing to copy into yet; the call still reports the size to build one.
    width = 0;
    height = 0;
    copy_(nullptr, 0, &width, &height, nullptr);
    if (width > 0 && height > 0) {
      EnsureBitmap(width, height);
    }
    return;
  }

  uint8_t* pixels = nullptr;
  auto access = bitmap_.PixelBuffer()
                    .as<::Windows::Storage::Streams::IBufferByteAccess>();
  if (FAILED(access->Buffer(&pixels)) || !pixels) {
    return;
  }

  const int32_t capacity = width_ * height_ * 4;
  if (copy_(pixels, capacity, &width, &height, &serial) == 1) {
    seen_ = serial;
    bitmap_.Invalidate();
    if (firstFrame_) {
      auto handler = std::move(firstFrame_);
      firstFrame_ = nullptr;
      handler();

      // The engine could not be told a size before it existed, so the first
      // frame is when the room it actually has is handed over.
      PushSize();
    }
    return;
  }

  // Zero with a size that is not ours means the engine resized its window.
  if (width > 0 && height > 0 && (width != width_ || height != height_)) {
    EnsureBitmap(width, height);
  }
}

bool EngineView::ToFrame(winrt::Windows::Foundation::Point const& point,
                         int32_t* x, int32_t* y) const {
  if (g_panelPresenting.load() && panel_) {
    // The panel shows the frame at one physical pixel per frame pixel, and
    // its points arrive in view pixels.
    const double fx = point.X * rawPerView_;
    const double fy = point.Y * rawPerView_;
    // A finger that slides off the edge is still a finger; APZ wants to hear
    // where it went, so the point is clamped rather than refused.
    *x = static_cast<int32_t>(std::clamp(fx, 0.0, double(fullWidth_ - 1)));
    *y = static_cast<int32_t>(std::clamp(fy, 0.0, double(fullHeight_ - 1)));
    return fullWidth_ > 0 && fullHeight_ > 0;
  }
  if (width_ <= 0 || height_ <= 0) {
    return false;
  }
  const double actualW = image_.ActualWidth();
  const double actualH = image_.ActualHeight();
  if (actualW <= 0 || actualH <= 0) {
    return false;
  }
  // Uniform means the frame is centred in whatever space it was given, so the
  // bands on either side of it are not part of the window and a point in them
  // belongs to nothing.
  const double scale = (std::min)(actualW / width_, actualH / height_);
  if (scale <= 0) {
    return false;
  }
  const double offsetX = (actualW - width_ * scale) / 2;
  const double offsetY = (actualH - height_ * scale) / 2;
  const double fx = (point.X - offsetX) / scale;
  const double fy = (point.Y - offsetY) / scale;
  if (fx < 0 || fy < 0 || fx >= width_ || fy >= height_) {
    return false;
  }
  *x = static_cast<int32_t>(fx);
  *y = static_cast<int32_t>(fy);
  return true;
}

EngineView::Finger* EngineView::FindFinger(uint32_t id) {
  for (auto& f : fingers_) {
    if (f.id == id) {
      return &f;
    }
  }
  return nullptr;
}

winrt::Windows::Foundation::Point EngineView::CoreMousePoint(
    winrt::Windows::Foundation::Point const& point) const {
  // CoreWindow reports in window coordinates, while ToFrame expects a point
  // local to the element that displays Gecko. Account for status-bar/safe-area
  // padding without applying the display scale twice.
  try {
    winrt::Windows::UI::Xaml::FrameworkElement target{nullptr};
    if (panel_) {
      target = panel_;
    } else if (image_) {
      target = image_;
    }
    if (target) {
      const auto origin = target.TransformToVisual(nullptr).TransformPoint({0, 0});
      return {point.X - origin.X, point.Y - origin.Y};
    }
  } catch (...) {
  }
  return point;
}

void EngineView::WireCoreMouse() {
  using winrt::Windows::Devices::Input::PointerDeviceType;
  using winrt::Windows::UI::Core::CoreWindow;
  using winrt::Windows::UI::Core::PointerEventArgs;

  try {
    if (coreWindow_) return;
    coreWindow_ = CoreWindow::GetForCurrentThread();
    if (!coreWindow_) return;

    const auto isMouse = [](auto const& point) {
      return point && point.PointerDevice() &&
             point.PointerDevice().PointerDeviceType() ==
                 PointerDeviceType::Mouse;
    };

    coreMouseMoved_ = coreWindow_.PointerMoved(
        [this, isMouse](CoreWindow const&, PointerEventArgs const& args) {
          if (gGamepadHelpShowing) return;
          auto point = args.CurrentPoint();
          if (!isMouse(point)) return;
          if (pointerLocked_) return;
          OnMoved(point.PointerId(), CoreMousePoint(point.Position()), true);
        });

    mouseDevice_ = winrt::Windows::Devices::Input::MouseDevice::GetForCurrentView();
    if (mouseDevice_) {
      rawMouseMoved_ = mouseDevice_.MouseMoved(
          [this](auto const&, winrt::Windows::Devices::Input::MouseEventArgs const& args) {
            if (!pointerLocked_ || !mouseDelta_) return;
            const auto delta = args.MouseDelta();
            mouseDelta_(delta.X, delta.Y);
          });
    }

    coreMousePressed_ = coreWindow_.PointerPressed(
        [this, isMouse](CoreWindow const&, PointerEventArgs const& args) {
          using winrt::Windows::UI::Input::PointerUpdateKind;
          if (gGamepadHelpShowing) return;
          auto point = args.CurrentPoint();
          if (!isMouse(point)) return;
          const auto properties = point.Properties();
          const auto position = CoreMousePoint(point.Position());
          const auto update = properties.PointerUpdateKind();
          if ((update == PointerUpdateKind::LeftButtonPressed ||
               properties.IsLeftButtonPressed()) &&
              !coreLeftDown_) {
            coreLeftDown_ = true;
            OnMouseButton(position, 0, true);
          }
          if ((update == PointerUpdateKind::MiddleButtonPressed ||
               properties.IsMiddleButtonPressed()) &&
              !coreMiddleDown_) {
            coreMiddleDown_ = true;
            OnMouseButton(position, 1, true);
          }
          if ((update == PointerUpdateKind::RightButtonPressed ||
               properties.IsRightButtonPressed()) &&
              !coreRightDown_) {
            coreRightDown_ = true;
            OnMouseButton(position, 2, true);
          }
        });

    coreMouseReleased_ = coreWindow_.PointerReleased(
        [this, isMouse](CoreWindow const&, PointerEventArgs const& args) {
          using winrt::Windows::UI::Input::PointerUpdateKind;
          if (gGamepadHelpShowing) return;
          auto point = args.CurrentPoint();
          if (!isMouse(point)) return;
          const auto properties = point.Properties();
          const auto position = CoreMousePoint(point.Position());
          const auto update = properties.PointerUpdateKind();
          if (coreLeftDown_ &&
              (update == PointerUpdateKind::LeftButtonReleased ||
               !properties.IsLeftButtonPressed())) {
            coreLeftDown_ = false;
            OnMouseButton(position, 0, false);
          }
          if (coreMiddleDown_ &&
              (update == PointerUpdateKind::MiddleButtonReleased ||
               !properties.IsMiddleButtonPressed())) {
            coreMiddleDown_ = false;
            OnMouseButton(position, 1, false);
          }
          if (coreRightDown_ &&
              (update == PointerUpdateKind::RightButtonReleased ||
               !properties.IsRightButtonPressed())) {
            coreRightDown_ = false;
            OnMouseButton(position, 2, false);
          }
        });

    coreMouseWheel_ = coreWindow_.PointerWheelChanged(
        [this, isMouse](CoreWindow const&, PointerEventArgs const& args) {
          if (gGamepadHelpShowing) return;
          auto point = args.CurrentPoint();
          if (!isMouse(point)) return;
          OnWheel(CoreMousePoint(point.Position()),
                  point.Properties().MouseWheelDelta());
        });
    Log::Write(L"mouse: CoreWindow stream attached");
  } catch (winrt::hresult_error const& error) {
    Log::Write(L"mouse: CoreWindow stream unavailable",
               std::wstring(error.message()));
  }
}

void EngineView::EnableMouse() { WireCoreMouse(); }

void EngineView::OnPressed(uint32_t id,
                           winrt::Windows::Foundation::Point const& point,
                           bool isMouse) {
  int32_t x = 0;
  int32_t y = 0;
  if (!ToFrame(point, &x, &y)) {
    return;
  }
  if (isMouse) {
    if (mouse_) {
      mouse_(0, x, y);
      mouse_(1, x, y);
    }
    pressed_ = true;
    pressedId_ = id;
    return;
  }
  if (touch_) {
    // A second finger is a second touch point, not the first one jumping:
    // the engine collects them by id into one touch event, and APZ makes a
    // pinch of two.
    if (Finger* f = FindFinger(id)) {
      f->x = x;
      f->y = y;
    } else {
      fingers_.push_back({id, x, y, x, y});
    }
    touch_(static_cast<int32_t>(id), 0, x, y);
    return;
  }
  if (pressed_) {
    return;  // the wheel-and-mouse fallback follows one finger only
  }
  pressed_ = true;
  pressedId_ = id;
  travelled_ = 0;
  lastX_ = point.X;
  lastY_ = point.Y;
}

void EngineView::OnMoved(uint32_t id,
                          winrt::Windows::Foundation::Point const& point,
                          bool isMouse) {
  int32_t x = 0;
  int32_t y = 0;
  if (!ToFrame(point, &x, &y)) {
    return;
  }

  if (isMouse) {
    lastInputX_ = x;
    lastInputY_ = y;
    haveInputPoint_ = true;
    if (mouse_) mouse_(0, x, y);
    return;
  }
  if (touch_) {
    Finger* f = FindFinger(id);
    if (!f) {
      return;
    }
    // The finger itself; APZ turns its path into a pan, a fling or a pinch.
    //
    // Only when it has actually gone somewhere. A digitizer reports a finger
    // resting on the glass over and over, and every one of those reports was
    // becoming a touchmove: the log shows six to nine of them for a tap that
    // moved nothing at all. A real touchscreen sends none, and a player that
    // reads the touch stream itself -- YouTube's does, in fullscreen, which is
    // why swipes work there and taps do not -- takes any touchmove as "this is
    // a drag, not a tap". Three device pixels is a little over one CSS pixel
    // here, far below anything a person means as a movement.
    if (std::abs(x - f->x) + std::abs(y - f->y) < 3) {
      return;
    }
    f->x = x;
    f->y = y;
    touch_(static_cast<int32_t>(id), 1, x, y);
    return;
  }

  if (!pressed_ || id != pressedId_ || !wheel_) {
    return;
  }
  const double dx = point.X - lastX_;
  const double dy = point.Y - lastY_;
  lastX_ = point.X;
  lastY_ = point.Y;
  travelled_ += std::abs(dx) + std::abs(dy);
  // HeadlessWidget negates what it is given, so a finger moving up -- a
  // negative delta -- becomes a positive wheel delta, which is scrolling down.
  wheel_(x, y, dx, dy);
}

void EngineView::OnReleased(uint32_t id,
                            winrt::Windows::Foundation::Point const& point,
                            bool isMouse) {
  if (isMouse) {
    if (pressed_ && id == pressedId_) {
      pressed_ = false;
      int32_t x = 0;
      int32_t y = 0;
      if (mouse_ && ToFrame(point, &x, &y)) {
        mouse_(2, x, y);
      }
    }
    return;
  }
  if (touch_) {
    Finger* f = FindFinger(id);
    if (!f) {
      return;
    }
    const Finger last = *f;
    fingers_.erase(fingers_.begin() + (f - fingers_.data()));
    int32_t x = 0;
    int32_t y = 0;
    if (!ToFrame(point, &x, &y)) {
      touch_(static_cast<int32_t>(id), 3, last.x, last.y);  // off the picture
      return;
    }
    touch_(static_cast<int32_t>(id), 2, x, y);
    if (std::abs(x - last.startX) + std::abs(y - last.startY) < 20) {
      // A tap. Where the finger was, in the frame's pixels -- the engine's
      // "tap:" line says where the page took it.
      Log::Write(L"touch: tap at " + std::to_wstring(x) + L"," +
                 std::to_wstring(y) + L" frame px (" +
                 std::to_wstring(static_cast<int>(point.X)) + L"," +
                 std::to_wstring(static_cast<int>(point.Y)) + L" view px)");
      tapKeyboardCheckAt_ = ::GetTickCount64() + 300;
    }
    return;
  }

  if (!pressed_ || id != pressedId_) {
    return;
  }
  pressed_ = false;
  if (!mouse_) {
    return;
  }
  int32_t x = 0;
  int32_t y = 0;
  if (!ToFrame(point, &x, &y)) {
    return;
  }
  // A finger never holds still; anything under a few pixels was meant as a tap.
  if (travelled_ > 12) {
    return;
  }
  mouse_(0, x, y);
  mouse_(1, x, y);
  mouse_(2, x, y);
}

void EngineView::OnCaptureLost(uint32_t id, bool isMouse) {
  // After a release this finger is already gone. Otherwise something took the
  // pointer away mid-gesture, and the engine must hear that the touch ended,
  // or it keeps a finger on the glass that no longer exists.
  if (!isMouse) {
    if (Finger* f = FindFinger(id)) {
      const Finger last = *f;
      fingers_.erase(fingers_.begin() + (f - fingers_.data()));
      if (touch_) {
        touch_(static_cast<int32_t>(id), 3, last.x, last.y);
      }
    }
  }
  if (pressed_ && id == pressedId_) {
    pressed_ = false;
  }
}

void EngineView::OnWheel(winrt::Windows::Foundation::Point const& point,
                         int32_t delta) {
  int32_t x = 0;
  int32_t y = 0;
  if (wheel_ && delta && ToFrame(point, &x, &y)) {
    lastInputX_ = x;
    lastInputY_ = y;
    haveInputPoint_ = true;
    // XAML uses the Win32 WHEEL_DELTA convention (120 per notch). The
    // headless Windows widget converts that to the configured three lines.
    wheel_(x, y, 0.0, static_cast<double>(delta));
  }
}

void EngineView::OnMouseButton(
    winrt::Windows::Foundation::Point const& point, int32_t button,
    bool pressed) {
  if (pointerLocked_) {
    if (mouseButton_) {
      mouseButton_(pressed ? 1 : 2, button, 0, 0);
    }
    return;
  }

  int32_t x = 0;
  int32_t y = 0;
  if (!ToFrame(point, &x, &y)) {
    return;
  }

  lastInputX_ = x;
  lastInputY_ = y;
  haveInputPoint_ = true;

  if (button == 0) {
    touched_ = true;
    declinedUntilTouch_ = false;
    if (!pressed) {
      tapKeyboardCheckAt_ = ::GetTickCount64() + 300;
    }
  } else if (button == 2) {
    Log::Write(std::wstring(L"mouse: right button ") +
               (pressed ? L"down, " : L"up, ") +
               (mouseButton_ ? L"sent to engine" : L"engine bridge missing"));
  }

  // Keep hover and the following button event at exactly the same point. This
  // matters for popup hit testing, since Firefox chrome menus are separate
  // headless widgets composited over the main browser window.
  if (mouse_) {
    mouse_(0, x, y);
  }
  if (mouseButton_) {
    mouseButton_(pressed ? 1 : 2, button, x, y);
  } else if (button == 0 && mouse_) {
    // An older engine still gets the left button through the original ABI.
    mouse_(pressed ? 1 : 2, x, y);
  }
}

bool EngineView::HandleGamepadKey(winrt::Windows::System::VirtualKey key) const {
  using winrt::Windows::System::VirtualKey;
  return xboxGamepad_ && gamepadState_ && gamepadWindowActive_ &&
         gamepadMode_ && key >= VirtualKey::GamepadA &&
         key <= VirtualKey::GamepadRightThumbstickLeft;
}

void EngineView::SetGamepadMode(bool enabled, bool showStatus) {
  if (gamepadMode_ == enabled) {
    return;
  }

  if (enabled) {
    try {
      auto app = Application::Current();
      previousPointerMode_ = app.RequiresPointerMode();
      app.RequiresPointerMode(ApplicationRequiresPointerMode::WhenRequested);
    } catch (winrt::hresult_error const& error) {
      Log::Write(L"gamepad: could not switch Xbox pointer mode",
                 std::wstring(error.message()));
      return;
    }
  } else {
    gamepadState_(0, 0, 0, 0, 0, 0, 0, 0);
    gamepadMenuPulseUntil_ = 0;
    try {
      Application::Current().RequiresPointerMode(previousPointerMode_);
    } catch (winrt::hresult_error const& error) {
      Log::Write(L"gamepad: could not restore Xbox pointer mode",
                 std::wstring(error.message()));
    }
  }

  gamepadMode_ = enabled;
  sink_.IsRightTapEnabled(!enabled);
  if (enabled) {
    sink_.PreventKeyboardDisplayOnProgrammaticFocus(true);
    PostToUi([this]() {
      if (!gamepadMode_ || (wanted_ && wanted_() == 1)) {
        return;
      }
      try {
        winrt::Windows::UI::ViewManagement::InputPane::GetForCurrentView().TryHide();
      } catch (winrt::hresult_error const&) {
      }
    });
  }
  Log::Write(enabled ? L"gamepad: Game Controls" : L"gamepad: Browsing Controls");
  if (!showStatus) {
    if (gamepadStatus_) {
      gamepadStatus_.Visibility(Visibility::Collapsed);
    }
    return;
  }

  if (!gamepadStatus_) {
    if (!host_) {
      return;
    }
    auto room = host_.try_as<Controls::Panel>();
    if (!room) {
      room = VisualTreeHelper::GetParent(host_).try_as<Controls::Panel>();
    }
    if (!room) {
      return;
    }
    gamepadStatus_ = Border();
    gamepadStatus_.HorizontalAlignment(HorizontalAlignment::Center);
    gamepadStatus_.VerticalAlignment(VerticalAlignment::Top);
    gamepadStatus_.Margin(Thickness{8, 50, 8, 8});
    gamepadStatus_.Padding(Thickness{14, 8, 14, 8});
    gamepadStatus_.Background(SolidColorBrush(
        winrt::Windows::UI::Color{235, 24, 24, 24}));
    gamepadStatus_.IsHitTestVisible(false);
    gamepadStatusText_ = TextBlock();
    gamepadStatusText_.Foreground(SolidColorBrush(
        winrt::Windows::UI::Color{255, 255, 255, 255}));
    gamepadStatus_.Child(gamepadStatusText_);
    Canvas::SetZIndex(gamepadStatus_, 100);
    room.Children().Append(gamepadStatus_);
  }
  gamepadStatusText_.TextWrapping(TextWrapping::Wrap);
  gamepadStatusText_.Text(enabled
      ? L"Game Controls · Hold Menu (☰) for 1 second, then release to browse"
      : L"Browsing · Press and hold the right stick (R3) for 1 second, then release to play");
  gamepadStatus_.Visibility(Visibility::Visible);
  gamepadStatusUntil_ = ::GetTickCount64() + 4500;
}

void EngineView::ResetGamepadMode() {
  SetGamepadMode(false, false);
  gamepadMenuDownAt_ = 0;
  gamepadMenuReady_ = false;
  gamepadStatusUntil_ = 0;
  if (gamepadStatus_) {
    gamepadStatus_.Visibility(Visibility::Collapsed);
  }
}

bool EngineView::RouteGamepadReading(
    winrt::Windows::Gaming::Input::GamepadReading const& reading,
    unsigned long long now) {
  if (!xboxGamepad_ || !gamepadState_) {
    return false;
  }
  using winrt::Windows::Gaming::Input::GamepadButtons;
  auto pressed = [&](GamepadButtons button) {
    return (static_cast<uint32_t>(reading.Buttons) &
            static_cast<uint32_t>(button)) != 0;
  };

  if (gGamepadHelpShowing) {
    return true;
  }
  if (gGamepadHelpAccepted) {
    if (pressed(GamepadButtons::A)) {
      return true;
    }
    gGamepadHelpAccepted = false;
    gamepadMenuDownAt_ = 0;
    gamepadMenuReady_ = false;
    SetGamepadMode(true);
  }

  const bool modeButtonPressed = pressed(gamepadMode_ ? GamepadButtons::Menu
                                                       : GamepadButtons::RightThumbstick);
  constexpr unsigned long long kModeHoldMs = 650;
  const bool held = gamepadMenuDownAt_ &&
                    now - gamepadMenuDownAt_ >= kModeHoldMs;
  if (held && !modeButtonPressed) {
    gamepadMenuDownAt_ = 0;
    gamepadMenuReady_ = false;
    SetGamepadMode(!gamepadMode_);
  } else if (!modeButtonPressed) {
    if (gamepadMode_ && gamepadMenuDownAt_) {
      gamepadMenuPulseUntil_ = now + 80;
    }
    gamepadMenuReady_ = true;
    gamepadMenuDownAt_ = 0;
  } else if (gamepadMenuReady_ && !gamepadMenuDownAt_) {
    gamepadMenuDownAt_ = now;
  }

  if (!gamepadMode_) {
    return false;
  }

  constexpr GamepadButtons buttons[] = {
      GamepadButtons::A, GamepadButtons::B, GamepadButtons::X, GamepadButtons::Y,
      GamepadButtons::LeftShoulder, GamepadButtons::RightShoulder,
      GamepadButtons::None, GamepadButtons::None, GamepadButtons::View,
      GamepadButtons::None, GamepadButtons::LeftThumbstick,
      GamepadButtons::RightThumbstick, GamepadButtons::DPadUp,
      GamepadButtons::DPadDown, GamepadButtons::DPadLeft, GamepadButtons::DPadRight,
  };
  uint32_t mask = 0;
  for (uint32_t index = 0; index < sizeof(buttons) / sizeof(buttons[0]); ++index) {
    if (pressed(buttons[index])) {
      mask |= 1u << index;
    }
  }
  if (now < gamepadMenuPulseUntil_) {
    mask |= 1u << 9;
  }
  const auto axis = [](double value) { return std::abs(value) < 0.05 ? 0.0 : value; };
  gamepadState_(1, mask, reading.LeftTrigger, reading.RightTrigger,
                axis(reading.LeftThumbstickX), axis(-reading.LeftThumbstickY),
                axis(reading.RightThumbstickX), axis(-reading.RightThumbstickY));
  return true;
}

static void ShowGamepadHelp(uint32_t automaticRequest, uint32_t manualRequest) {
  using winrt::Windows::Storage::ApplicationData;
  using winrt::Windows::Foundation::IReference;
  static uint32_t handledAutomatic = 0;
  static uint32_t handledManual = 0;
  static unsigned long long retryAfter = 0;
  const bool manual = manualRequest != handledManual;
  if (gGamepadHelpShowing ||
      (!manual && automaticRequest == handledAutomatic) ||
      ::GetTickCount64() < retryAfter) {
    return;
  }

  gGamepadHelpShowing = true;
  [](uint32_t automaticRequest, uint32_t manualRequest,
     bool manual) -> winrt::fire_and_forget {
    try {
      auto settings = ApplicationData::Current().LocalSettings().Values();
      constexpr wchar_t kSetting[] = L"ShowGamepadControlsHelp";
      const bool showAutomatically =
          winrt::unbox_value_or<bool>(settings.TryLookup(kSetting), true);
      if (manual || showAutomatically) {
        ContentDialog dialog;
        dialog.Title(winrt::box_value(L"Game Controls"));

        StackPanel content;
        content.Spacing(12);
        TextBlock instructions;
        instructions.TextWrapping(TextWrapping::Wrap);
        instructions.Text(
            L"Game Controls sends controller input directly to the site.\n\n"
            L"To play, select Use game controls below. While browsing, you can also "
            L"press the right stick in (R3), hold for about a second, then release.\n\n"
            L"To return to browsing, hold Menu (☰) for about a second, then release. "
            L"A quick press sends Menu to the game.");
        content.Children().Append(instructions);

        CheckBox showAgain;
        showAgain.Content(winrt::box_value(
            L"Show this message whenever a site requests gamepad access"));
        showAgain.IsChecked(
            winrt::box_value(showAutomatically).as<IReference<bool>>());
        content.Children().Append(showAgain);
        dialog.Content(content);
        dialog.PrimaryButtonText(L"Use game controls");
        dialog.CloseButtonText(L"Keep browsing");
        const auto result = co_await dialog.ShowAsync();

        const auto checked = showAgain.IsChecked();
        settings.Insert(kSetting, winrt::box_value(checked && checked.Value()));
        gGamepadHelpAccepted = result == ContentDialogResult::Primary;
      }
      handledAutomatic = automaticRequest;
      handledManual = manualRequest;
    } catch (winrt::hresult_error const&) {
      // UWP allows one ContentDialog at a time on the UI thread.
      retryAfter = ::GetTickCount64() + 1000;
    }
    gGamepadHelpShowing = false;
  }(automaticRequest, manualRequest, manual);
}

void EngineView::PollGamepad() {
  if (!gamepadWindowActive_ || gamepadApiUnavailable_ ||
      (!wheel_ && !gamepadState_)) {
    return;
  }

  const unsigned long long now = ::GetTickCount64();
  if (gamepadState_ && !gamepadMode_ && host_) {
    ShowGamepadHelp(gamepadHelpRequests_ ? gamepadHelpRequests_() : 0,
                    gamepadPromptRequests_ ? gamepadPromptRequests_() : 0);
  }
  if (gamepadStatus_ && gamepadStatusUntil_ && now >= gamepadStatusUntil_) {
    gamepadStatus_.Visibility(Visibility::Collapsed);
    gamepadStatusUntil_ = 0;
  }
  if (!lastGamepadPoll_) {
    lastGamepadPoll_ = now;
    return;
  }
  // Do not turn a breakpoint, suspend, or a slow frame into one enormous
  // scroll. The normal rendering cadence is about 16 ms.
  const auto elapsed = (std::min)(now - lastGamepadPoll_, 100ull);
  lastGamepadPoll_ = now;

  const bool changed =
      gGamepadListChanged.exchange(false, std::memory_order_relaxed);
  const bool needsDiscovery =
      !lastGamepadDiscovery_ ||
      (!gGamepadEventsAvailable.load(std::memory_order_relaxed) &&
       now - lastGamepadDiscovery_ >= 5000);
  try {
    if (changed || needsDiscovery) {
      lastGamepadDiscovery_ = now;
      using winrt::Windows::Gaming::Input::Gamepad;
      const auto pads = Gamepad::Gamepads();
      const Gamepad next = pads.Size() ? pads.GetAt(0) : nullptr;
      if (next != gamepad_) {
        ResetGamepadMode();
        gamepad_ = next;
      }
    }
    if (!gamepad_) {
      return;
    }
    const auto reading = gamepad_.GetCurrentReading();
    if (RouteGamepadReading(reading, now) || !wheel_) {
      return;
    }
    const double value = reading.RightThumbstickY;
    constexpr double kDeadZone = 0.18;
    const double magnitude = std::abs(value);
    if (magnitude <= kDeadZone) {
      return;
    }

    // Remove the stick's dead zone, then use a squared response so gentle
    // movement remains controllable while full tilt reaches about nine mouse
    // wheel notches per second.
    double amount = (magnitude - kDeadZone) / (1.0 - kDeadZone);
    amount *= amount;
    if (value < 0) {
      amount = -amount;
    }
    const double delta = amount * 1080.0 *
                         (static_cast<double>(elapsed) / 1000.0);
    if (delta == 0.0) {
      return;
    }

    const int32_t x = haveInputPoint_ ? lastInputX_ : fullWidth_ / 2;
    const int32_t y = haveInputPoint_ ? lastInputY_ : fullHeight_ / 2;
    if (x >= 0 && y >= 0 && fullWidth_ > 0 && fullHeight_ > 0) {
      wheel_(x, y, 0.0, delta);
    }
  } catch (winrt::hresult_error const& error) {
    ResetGamepadMode();
    if (!gamepad_) {
      gamepadApiUnavailable_ = true;
      Log::Write(L"gamepad: input API unavailable", std::wstring(error.message()));
      return;
    }
    gamepad_ = nullptr;
    gGamepadListChanged.store(true, std::memory_order_relaxed);
  }
}

void EngineView::SetScreen(double viewWidth, double viewHeight) {
  const int32_t width = static_cast<int32_t>(viewWidth * rawPerView_ + 0.5);
  const int32_t height = static_cast<int32_t>(viewHeight * rawPerView_ + 0.5);
  if (width <= 0 || height <= 0 ||
      (width == screenWidth_ && height == screenHeight_)) {
    return;
  }
  screenWidth_ = width;
  screenHeight_ = height;
  if (screen_fn_) {
    screen_fn_(width, height);
  }
}

void EngineView::SetDpi(double dpi) {
  const int32_t value = static_cast<int32_t>(dpi + 0.5);
  if (value <= 0 || value == dpi_) {
    return;
  }
  dpi_ = value;
  Log::Write(L"view: the display is " + std::to_wstring(value) + L" dpi" +
             (dpi_fn_ ? L", telling the engine now"
                      : L", the engine is not up yet"));
  if (dpi_fn_) {
    dpi_fn_(dpi_);
  }
}

void EngineView::Start() {
  if (tick_.value) {
    return;
  }
  if (xboxGamepad_) {
    auto window = winrt::Windows::UI::Core::CoreWindow::GetForCurrentThread();
    if (window) {
      gamepadWindowActive_ = true;
      gamepadAccelerator_ = window.Dispatcher().AcceleratorKeyActivated(
          winrt::auto_revoke, [this](auto const&, auto const& args) {
            if (HandleGamepadKey(args.VirtualKey())) {
              args.Handled(true);
            }
          });
      gamepadActivated_ = window.Activated([this](auto const&, auto const& args) {
        using winrt::Windows::UI::Core::CoreWindowActivationState;
        gamepadWindowActive_ =
            args.WindowActivationState() != CoreWindowActivationState::Deactivated;
        if (!gamepadWindowActive_) {
          ResetGamepadMode();
        }
      });
    }
  }
  tick_ = CompositionTarget::Rendering(
      [this](winrt::Windows::Foundation::IInspectable const&,
             winrt::Windows::Foundation::IInspectable const&) { Tick(); });
}

void EngineView::Stop() {
  ResetGamepadMode();
  gamepadAccelerator_.revoke();
  if (gamepadActivated_.value) {
    if (auto window = winrt::Windows::UI::Core::CoreWindow::GetForCurrentThread()) {
      window.Activated(gamepadActivated_);
    }
    gamepadActivated_ = {};
  }
  pointerLocked_ = false;
  if (mouseDevice_ && rawMouseMoved_.value) {
    mouseDevice_.MouseMoved(rawMouseMoved_);
    rawMouseMoved_ = {};
  }
  if (set_pointer_lock_) {
    set_pointer_lock_(nullptr);
  }
  if (gActiveEngineView == this) {
    gActiveEngineView = nullptr;
  }
  if (tick_.value) {
    CompositionTarget::Rendering(tick_);
    tick_ = {};
  }
}

}  // namespace gecko_w10m::client
