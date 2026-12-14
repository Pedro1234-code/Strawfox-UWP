#include "pch.h"
#include "WebApps/Bridge.h"
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Security.Cryptography.h>
#include <winrt/Windows.Security.Cryptography.Certificates.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Storage.Pickers.h>
#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.UI.Core.h>
#include <vector>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Web.Http.h>
#include <winrt/Windows.Web.Http.Filters.h>
#include <winrt/Windows.Web.Http.Headers.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Media.Imaging.h>
#include <winrt/Windows.Web.h>
#include <chrono>
#include <mutex>
#include <thread>

namespace gecko_w10m::webapps {
using namespace winrt;
using namespace winrt::Windows::Data::Json;
using namespace winrt::Windows::Web::Http;
using winrt::Windows::Foundation::Uri;

namespace {
std::mutex gate;
Reply dispatch = nullptr;
std::wstring pending;
bool queued = false;
void Send(Reply reply, JsonObject const& data) {
  reply(to_string(data.Stringify()).c_str());
}
void Activate(Reply reply, std::wstring const& id) {
  JsonObject event;
  event.SetNamedValue(L"op", JsonValue::CreateStringValue(L"webapp.activate"));
  event.SetNamedValue(L"app", JsonValue::CreateStringValue(id));
  Send(reply,event);
}

void Check(HttpResponseMessage const& response) {
  if (!response.IsSuccessStatusCode()) {
    throw hresult_error(E_FAIL,L"Device Portal HTTP " +
        to_hstring(static_cast<int>(response.StatusCode())));
  }
}
void Result(hstring const& text, bool final) {
  JsonObject data;
  if (!JsonObject::TryParse(text, data)) {
    if (final) throw hresult_error(E_FAIL,L"Unexpected Device Portal response.");
    return;
  }
  if (!data.GetNamedBoolean(L"Success",!final) || data.GetNamedNumber(L"Code",0) != 0) {
    throw hresult_error(E_FAIL,data.GetNamedString(L"Reason",L"Package installation failed."));
  }
}

// Runs on the bridge worker. Never accept a destination or file path from the page.
fire_and_forget ExportAppx(JsonObject msg, JsonObject result, Reply reply) {
  try {
    auto data = winrt::Windows::Security::Cryptography::CryptographicBuffer::
        DecodeFromBase64String(msg.GetNamedString(L"package"));
    auto name = msg.GetNamedString(L"name", L"WebApp");
    auto dispatcher = winrt::Windows::ApplicationModel::Core::CoreApplication::
        MainView().CoreWindow().Dispatcher();
    co_await winrt::resume_foreground(dispatcher);
    winrt::Windows::Storage::Pickers::FileSavePicker picker;
    picker.FileTypeChoices().Insert(L"APPX", single_threaded_vector<hstring>(
        std::vector<hstring>{L".appx"}));
    picker.DefaultFileExtension(L".appx");
    picker.SuggestedFileName(name);
    auto file = co_await picker.PickSaveFileAsync();
    co_await winrt::resume_background();
    if (file) {
      co_await winrt::Windows::Storage::FileIO::WriteBufferAsync(file, data);
    } else {
      result.SetNamedValue(L"cancelled", JsonValue::CreateBooleanValue(true));
    }
  } catch (...) {
    result.SetNamedValue(L"error", JsonValue::CreateStringValue(
        hstring(L"Export failed. ") + to_message()));
  }
  Send(reply, result);
}

fire_and_forget ShowLoopbackHelp() {
  try {
    auto dispatcher = winrt::Windows::ApplicationModel::Core::CoreApplication::
        MainView().CoreWindow().Dispatcher();
    co_await winrt::resume_foreground(dispatcher);
    namespace xaml = winrt::Windows::UI::Xaml;
    namespace controls = winrt::Windows::UI::Xaml::Controls;
    controls::ContentDialog dialog;
    dialog.Title(box_value(L"Set up loopback acess"));
    dialog.CloseButtonText(L"Close");
    controls::StackPanel content;
    content.Spacing(10);
    controls::TextBlock instructions;
    instructions.TextWrapping(xaml::TextWrapping::Wrap);
    instructions.Text(L"Strawfox could not reach Xbox Device Portal on localhost. "
        L"Follow the instructions to enable loopback access so Strawfox can install "
        L"web apps, then try again.");
    content.Children().Append(instructions);
    controls::Image qr;
    qr.Width(225);
    qr.Height(225);
    qr.Source(xaml::Media::Imaging::BitmapImage(Uri(L"ms-appx:///Assets/LoopbackHelp.png")));
    content.Children().Append(qr);
    controls::TextBlock caption;
    caption.Text(L"Scan this on your phone for the instructions");
    caption.TextWrapping(xaml::TextWrapping::Wrap);
    caption.TextAlignment(xaml::TextAlignment::Center);
    content.Children().Append(caption);
    controls::ScrollViewer scroll;
    scroll.Content(content);
    dialog.Content(scroll);
    co_await dialog.ShowAsync();
  } catch (...) {
    // Keep the original installation error if another dialog is active.
  }
}

template<typename Request>
HttpResponseMessage PortalRequest(Request request) {
  try {
    return request().get();
  } catch (hresult_error const& error) {
    using winrt::Windows::Web::WebErrorStatus;
    const auto status = winrt::Windows::Web::WebError::GetStatus(error.code());
    if (error.code() == E_ACCESSDENIED || status == WebErrorStatus::CannotConnect ||
        status == WebErrorStatus::HostNameNotResolved || status == WebErrorStatus::Timeout ||
        status == WebErrorStatus::ConnectionAborted || status == WebErrorStatus::ConnectionReset ||
        status == WebErrorStatus::Disconnected) {
      ShowLoopbackHelp();
    }
    throw;
  }
}

void Install(JsonObject const& msg) {
  using winrt::Windows::Security::Cryptography::Certificates::ChainValidationResult;
  Filters::HttpBaseProtocolFilter filter;
  filter.AllowAutoRedirect(false);
  filter.AllowUI(false);
  filter.CacheControl().ReadBehavior(Filters::HttpCacheReadBehavior::NoCache);
  filter.CacheControl().WriteBehavior(Filters::HttpCacheWriteBehavior::NoCache);
  filter.IgnorableServerCertificateErrors().Append(ChainValidationResult::Untrusted);
  filter.IgnorableServerCertificateErrors().Append(ChainValidationResult::InvalidName);
  HttpClient client(filter);
  Uri root(L"https://localhost:11443/");
  Uri state(root.AbsoluteUri(),L"api/app/packagemanager/state");
  Check(PortalRequest([&] { return client.GetAsync(root); }));
  for (auto const& cookie : filter.CookieManager().GetCookies(root)) {
    if (cookie.Name() == L"CSRF-Token")
      client.DefaultRequestHeaders().TryAppendWithoutValidation(L"X-CSRF-Token",cookie.Value());
  }
  auto getState = [&] { return client.GetAsync(state); };
  if (PortalRequest(getState).StatusCode() == HttpStatusCode::NoContent)
    throw hresult_error(E_FAIL,L"Device Portal is busy. Try again later.");
  HttpMultipartFormDataContent body;
  auto part = [&](wchar_t const* key, wchar_t const* name) {
    auto data = winrt::Windows::Security::Cryptography::CryptographicBuffer::DecodeFromBase64String(
        msg.GetNamedString(key));
    HttpBufferContent content(data);
    content.Headers().ContentType(Headers::HttpMediaTypeHeaderValue(L"application/octet-stream"));
    body.Add(content,name,name);
  };
  part(L"package",L"WebApp.appx");
  part(L"certificate",L"WebApp.cer");
  auto response = PortalRequest([&] { return client.PostAsync(Uri(root.AbsoluteUri(),
      L"api/app/packagemanager/package?package=WebApp.appx"),body); });
  Check(response);
  Result(response.Content().ReadAsStringAsync().get(),false);
  for (int i=0;i<90;i++) {
    std::this_thread::sleep_for(std::chrono::seconds(1));
    auto progress = PortalRequest(getState);
    if (progress.StatusCode() == HttpStatusCode::NoContent) continue;
    Check(progress);
    Result(progress.Content().ReadAsStringAsync().get(),true);
    return;
  }
  throw hresult_error(E_FAIL,L"Installation timed out.");
}
}

void Open(std::wstring id) {
  std::lock_guard<std::mutex> lock(gate);
  if (dispatch) Activate(dispatch,id);
  else { pending = std::move(id); queued = true; }
}

void Handle(JsonObject const& msg, Reply reply) {
  if (!reply) return;
  JsonObject result;
  if (msg.GetNamedString(L"op") == L"webapp.ready") {
    result.SetNamedValue(L"op",JsonValue::CreateStringValue(L"webapp.ready"));
    const auto package = winrt::Windows::ApplicationModel::Package::Current();
    result.SetNamedValue(L"family",JsonValue::CreateStringValue(package.Id().FamilyName()));
    result.SetNamedValue(L"packageRoot",JsonValue::CreateStringValue(package.InstalledLocation().Path()));
    result.SetNamedValue(L"localRoot",JsonValue::CreateStringValue(
        winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path()));
    std::lock_guard<std::mutex> lock(gate);
    dispatch = reply;
    Send(reply,result);
    if (queued) { Activate(reply,pending); queued = false; }
    return;
  }
  result.SetNamedValue(L"op",JsonValue::CreateStringValue(L"webapp.result"));
  result.SetNamedValue(L"app",msg.GetNamedValue(L"app"));
  if (msg.GetNamedString(L"op") == L"webapp.export") {
    ExportAppx(msg, result, reply);
    return;
  }
  try {
    Install(msg);
  } catch (...) {
    result.SetNamedValue(L"error",JsonValue::CreateStringValue(
        hstring(L"Installation failed. ") + to_message()));
  }
  Send(reply,result);
}
}
