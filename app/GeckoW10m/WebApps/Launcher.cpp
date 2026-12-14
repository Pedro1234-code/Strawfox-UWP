#include <windows.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.ApplicationModel.Activation.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Interop.h>
#include <winrt/Windows.UI.Xaml.Markup.h>
using namespace winrt;
using namespace Windows::UI::Xaml;
using namespace Windows::ApplicationModel;

struct LauncherApp : ApplicationT<LauncherApp, Markup::IXamlMetadataProvider> {
  Markup::IXamlType GetXamlType(Interop::TypeName const&) { return nullptr; }
  Markup::IXamlType GetXamlType(hstring const&) { return nullptr; }
  com_array<Markup::XmlnsDefinition> GetXmlnsDefinitions() { return {}; }

  void OnLaunched(Activation::LaunchActivatedEventArgs const&) {
    Controls::TextBlock status;
    status.HorizontalAlignment(HorizontalAlignment::Center);
    status.VerticalAlignment(VerticalAlignment::Center);
    status.Text(L"Opening Strawfox…");
    Window::Current().Content(status);
    Window::Current().Activate();
    Launch(status);
  }

  fire_and_forget Launch(Controls::TextBlock status) {
    auto lifetime = get_strong();
    try {
      auto package = Package::Current();
      auto file = co_await package.InstalledLocation().GetFileAsync(L"Browser.txt");
      Windows::System::LauncherOptions options;
      options.TargetApplicationPackageFamilyName(co_await Windows::Storage::FileIO::ReadTextAsync(file));
      auto site = co_await package.InstalledLocation().GetFileAsync(L"Site.txt");
      auto url = co_await Windows::Storage::FileIO::ReadTextAsync(site);
      Windows::Foundation::Uri uri(hstring(L"strawfox://webapp/?url=") + Windows::Foundation::Uri::EscapeComponent(url));
      if (co_await Windows::System::Launcher::LaunchUriAsync(uri, options)) {
        Application::Current().Exit();
        co_return;
      }
    } catch (...) {}
    status.Text(L"Could not open Strawfox. Check that the standalone browser is installed.");
  }
};

int __stdcall wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
  init_apartment(apartment_type::multi_threaded);
  Application::Start([](auto&&) { make<LauncherApp>(); });
  return 0;
}
