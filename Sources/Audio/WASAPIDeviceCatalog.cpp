#include "PlatformAudioDeviceCatalog.h"

#define NOMINMAX
#include <Windows.h>
#include <Mmdeviceapi.h>
#include <Propkey.h>
#include <Functiondiscoverykeys_devpkey.h>
#include <Propvarutil.h>

#include <memory>
#include <optional>

namespace auralis::audio {
namespace {

std::string Utf8(const wchar_t *value) {
  if (!value) return {};
  const int needed = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value,
                                         -1, nullptr, 0, nullptr, nullptr);
  if (needed <= 1) return {};
  std::string result(static_cast<size_t>(needed), '\0');
  WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, -1, result.data(),
                      needed, nullptr, nullptr);
  result.pop_back();
  return result;
}

template <typename T> struct ReleasePtr {
  void operator()(T *pointer) const noexcept {
    if (pointer) pointer->Release();
  }
};

template <typename T> using ComPtr = std::unique_ptr<T, ReleasePtr<T>>;

std::optional<std::wstring> DefaultDeviceId(IMMDeviceEnumerator *enumerator,
                                            EDataFlow flow) {
  IMMDevice *raw = nullptr;
  if (FAILED(enumerator->GetDefaultAudioEndpoint(flow, eMultimedia, &raw)))
    return std::nullopt;
  ComPtr<IMMDevice> device(raw);
  LPWSTR id = nullptr;
  if (FAILED(device->GetId(&id))) return std::nullopt;
  std::wstring value(id);
  CoTaskMemFree(id);
  return value;
}

void AppendFlow(IMMDeviceEnumerator *enumerator, EDataFlow flow,
                const std::optional<std::wstring> &defaultId,
                std::vector<DeviceInfo> *result) {
  IMMDeviceCollection *rawCollection = nullptr;
  if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE,
                                            &rawCollection)))
    return;
  ComPtr<IMMDeviceCollection> collection(rawCollection);
  UINT count = 0;
  if (FAILED(collection->GetCount(&count))) return;
  for (UINT index = 0; index < count; ++index) {
    IMMDevice *rawDevice = nullptr;
    if (FAILED(collection->Item(index, &rawDevice))) continue;
    ComPtr<IMMDevice> device(rawDevice);

    LPWSTR rawId = nullptr;
    if (FAILED(device->GetId(&rawId))) continue;
    const std::wstring wideId(rawId);
    CoTaskMemFree(rawId);

    IPropertyStore *rawProperties = nullptr;
    if (FAILED(device->OpenPropertyStore(STGM_READ, &rawProperties))) continue;
    ComPtr<IPropertyStore> properties(rawProperties);
    PROPVARIANT friendlyName;
    PropVariantInit(&friendlyName);
    const HRESULT nameStatus =
        properties->GetValue(PKEY_Device_FriendlyName, &friendlyName);
    DeviceInfo info;
    info.id = Utf8(wideId.c_str());
    info.name = SUCCEEDED(nameStatus) && friendlyName.vt == VT_LPWSTR
                    ? Utf8(friendlyName.pwszVal)
                    : info.id;
    info.flow = flow == eCapture ? DeviceFlow::Input : DeviceFlow::Output;
    info.isDefault = defaultId && *defaultId == wideId;
    PropVariantClear(&friendlyName);
    result->push_back(std::move(info));
  }
}

} // namespace

std::vector<DeviceInfo>
PlatformAudioDeviceCatalog::Enumerate(std::string *error) {
  const HRESULT initialized =
      CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  const bool ownsCom = initialized == S_OK || initialized == S_FALSE;
  if (FAILED(initialized) && initialized != RPC_E_CHANGED_MODE) {
    if (error) *error = "CoInitializeEx failed for WASAPI discovery";
    return {};
  }

  IMMDeviceEnumerator *rawEnumerator = nullptr;
  const HRESULT status = CoCreateInstance(
      __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
      __uuidof(IMMDeviceEnumerator), reinterpret_cast<void **>(&rawEnumerator));
  if (FAILED(status)) {
    if (ownsCom) CoUninitialize();
    if (error) *error = "MMDeviceEnumerator is unavailable";
    return {};
  }
  ComPtr<IMMDeviceEnumerator> enumerator(rawEnumerator);
  std::vector<DeviceInfo> result;
  AppendFlow(enumerator.get(), eCapture,
             DefaultDeviceId(enumerator.get(), eCapture), &result);
  AppendFlow(enumerator.get(), eRender,
             DefaultDeviceId(enumerator.get(), eRender), &result);
  enumerator.reset();
  if (ownsCom) CoUninitialize();
  if (result.empty() && error) *error = "WASAPI reported no active endpoints";
  return result;
}

const char *PlatformAudioDeviceCatalog::BackendName() noexcept {
  return "WASAPI";
}

} // namespace auralis::audio
