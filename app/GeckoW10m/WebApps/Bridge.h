#pragma once
#include <string>
#include <winrt/Windows.Data.Json.h>

namespace gecko_w10m::webapps {
using Reply = void(*)(const char*);
void Open(std::wstring id);
void Handle(winrt::Windows::Data::Json::JsonObject const& msg, Reply reply);
}
