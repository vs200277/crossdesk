#include "clipboard.h"

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>

#include <string>
#include <cstring>
#include <vector>

#include "platform/clipboard_backend.h"
#include "rd_log.h"
#include "filesystem_utf8.h"
#include "thumbnail/stb_image.h"
#include "thumbnail/stb_image_write.h"

namespace crossdesk {
namespace {

HWND g_clipboard_window = nullptr;
constexpr const char* kClipboardWindowClass = "CrossDeskClipboardMonitor";

LRESULT CALLBACK ClipboardWindowProc(HWND window, UINT message, WPARAM wparam,
                                     LPARAM lparam) {
  if (message == WM_CLIPBOARDUPDATE) {
    platform::HandleClipboardChange();
    return 0;
  }
  return DefWindowProc(window, message, wparam, lparam);
}

}  // namespace

std::string Clipboard::GetText() {
  if (!OpenClipboard(nullptr)) {
    LOG_ERROR("Clipboard::GetText: failed to open clipboard");
    return {};
  }

  std::string result;
  HANDLE data = GetClipboardData(CF_UNICODETEXT);
  if (data) {
    const wchar_t* text = static_cast<const wchar_t*>(GlobalLock(data));
    if (text) {
      const int size =
          WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
      if (size > 1) {
        result.resize(static_cast<size_t>(size));
        WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), size,
                            nullptr, nullptr);
        result.resize(static_cast<size_t>(size - 1));
      }
      GlobalUnlock(data);
    }
  }
  CloseClipboard();
  return result;
}

bool Clipboard::SetText(const std::string& text) {
  if (!OpenClipboard(nullptr)) {
    LOG_ERROR("Clipboard::SetText: failed to open clipboard");
    return false;
  }
  if (!EmptyClipboard()) {
    LOG_ERROR("Clipboard::SetText: failed to empty clipboard");
    CloseClipboard();
    return false;
  }

  const int size =
      MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
  HGLOBAL memory =
      size > 0 ? GlobalAlloc(GMEM_MOVEABLE, size * sizeof(wchar_t)) : nullptr;
  if (!memory) {
    LOG_ERROR("Clipboard::SetText: failed to allocate memory");
    CloseClipboard();
    return false;
  }

  wchar_t* output = static_cast<wchar_t*>(GlobalLock(memory));
  if (!output) {
    GlobalFree(memory);
    CloseClipboard();
    return false;
  }
  MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, output, size);
  GlobalUnlock(memory);
  if (!SetClipboardData(CF_UNICODETEXT, memory)) {
    GlobalFree(memory);
    CloseClipboard();
    return false;
  }
  CloseClipboard();
  return true;
}

bool Clipboard::HasText() {
  if (!OpenClipboard(nullptr)) return false;
  const bool result = IsClipboardFormatAvailable(CF_UNICODETEXT) ||
                      IsClipboardFormatAvailable(CF_TEXT);
  CloseClipboard();
  return result;
}

std::optional<std::vector<std::string>> Clipboard::GetFiles() {
  if (!IsClipboardFormatAvailable(CF_HDROP)) return std::vector<std::string>{};
  // Preserve file precedence when another process briefly holds the clipboard.
  if (!OpenClipboard(nullptr)) return std::nullopt;
  const auto drop = static_cast<HDROP>(GetClipboardData(CF_HDROP));
  std::vector<std::string> paths;
  const UINT count = drop ? DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0) : 0;
  if (count <= 128) for (UINT i = 0; i < count; ++i) {
    const UINT size = DragQueryFileW(drop, i, nullptr, 0);
    std::wstring path(size + 1, L'\0');
    if (!size || !DragQueryFileW(drop, i, path.data(), size + 1)) break;
    path.resize(size);
    const auto utf8 = std::filesystem::path(path).u8string();
    paths.emplace_back(utf8.begin(), utf8.end());
  }
  CloseClipboard();
  if (!count || paths.size() != count) return std::nullopt;
  return paths;
}

uint64_t Clipboard::ChangeCount() { return GetClipboardSequenceNumber(); }

bool Clipboard::SetFiles(const std::vector<std::string>& paths) {
  if (paths.empty()) return false;
  std::wstring list;
  for (const auto& path : paths) {
    const auto native = PathFromUtf8(path);
    if (!native.is_absolute()) return false;
    list.append(native.native()); list.push_back(L'\0');
  }
  list.push_back(L'\0');
  HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT,
                               sizeof(DROPFILES) + list.size() * sizeof(wchar_t));
  if (!memory) return false;
  auto* drop = static_cast<DROPFILES*>(GlobalLock(memory));
  if (!drop) { GlobalFree(memory); return false; }
  drop->pFiles = sizeof(DROPFILES); drop->fWide = TRUE;
  memcpy(reinterpret_cast<char*>(drop) + sizeof(DROPFILES), list.data(),
         list.size() * sizeof(wchar_t));
  GlobalUnlock(memory);
  // OpenClipboard(NULL) cannot own a clipboard after EmptyClipboard().
  static HWND owner = CreateWindowExW(0, L"STATIC", L"CrossDesk file clipboard",
      0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
  if (!owner || !OpenClipboard(owner)) { GlobalFree(memory); return false; }
  const bool ok = EmptyClipboard() && SetClipboardData(CF_HDROP, memory);
  if (!ok) GlobalFree(memory);
  if (ok) {
    // Explorer must copy these temporary files, even if the source used Cut.
    HGLOBAL effect = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
    if (effect) {
      auto* value = static_cast<DWORD*>(GlobalLock(effect));
      if (value) {
        *value = DROPEFFECT_COPY; GlobalUnlock(effect);
        if (!SetClipboardData(RegisterClipboardFormatW(L"Preferred DropEffect"), effect))
          GlobalFree(effect);
      } else GlobalFree(effect);
    }
  }
  CloseClipboard();
  return ok;
}

namespace {

void AppendPng(void* context, void* data, int size) {
  auto* png = static_cast<std::string*>(context);
  png->append(static_cast<const char*>(data), static_cast<size_t>(size));
}

bool EncodePng(const uint8_t* rgba, int width, int height, std::string* png) {
  png->clear();
  return stbi_write_png_to_func(AppendPng, png, width, height, 4, rgba,
                                width * 4) != 0;
}

uint8_t mask_shift(DWORD mask) {
  uint8_t shift = 0;
  if (mask) {
    while (!(mask & 1)) { mask >>= 1; ++shift; }
  }
  return shift;
}

uint8_t bit_count(DWORD value) {
  uint8_t count = 0;
  while (value) { value &= value - 1; ++count; }
  return count;
}

uint8_t scale_sample(DWORD value, DWORD mask) {
  const DWORD bits = mask ? bit_count(mask) : 0;
  if (!bits) return 0;
  if (bits <= 8)
    return static_cast<uint8_t>(value * 0xff / ((1u << bits) - 1));
  return static_cast<uint8_t>(value >> (bits - 8));
}

// Accepts 24/32bpp BI_RGB and 32bpp BI_BITFIELDS bottom-up or top-down DIBs.
bool DibToRgba(const BITMAPINFO* info, const void* bits, int* width, int* height,
               std::vector<uint8_t>* rgba) {
  const auto& header = info->bmiHeader;
  if (header.biWidth <= 0 || header.biHeight == 0 ||
      header.biPlanes != 1 || header.biCompression != BI_RGB &&
                                         header.biCompression != BI_BITFIELDS)
    return false;
  const bool bottom_up = header.biHeight > 0;
  const int rows = bottom_up ? static_cast<int>(header.biHeight)
                             : -static_cast<int>(header.biHeight);
  const int bpp = header.biCompression == BI_BITFIELDS ? 32 : header.biBitCount;
  if (header.biCompression == BI_RGB && bpp != 24 && bpp != 32) return false;

  DWORD red_mask = 0x00ff0000, green_mask = 0x0000ff00, blue_mask = 0x000000ff;
  if (header.biCompression == BI_BITFIELDS) {
    if (header.biSize >= sizeof(BITMAPV5HEADER)) {
      const auto* v5 = reinterpret_cast<const BITMAPV5HEADER*>(info);
      red_mask = v5->bV5RedMask;
      green_mask = v5->bV5GreenMask;
      blue_mask = v5->bV5BlueMask;
    } else {
      const auto* masks = reinterpret_cast<const DWORD*>(
          reinterpret_cast<const uint8_t*>(info) + header.biSize);
      red_mask = masks[0]; green_mask = masks[1]; blue_mask = masks[2];
    }
  }
  const uint8_t red_shift = mask_shift(red_mask);
  const uint8_t green_shift = mask_shift(green_mask);
  const uint8_t blue_shift = mask_shift(blue_mask);

  rgba->assign(static_cast<size_t>(rows) * header.biWidth * 4, 0);
  auto* out = rgba->data();
  for (int y = 0; y < rows; ++y) {
    const uint8_t* row = static_cast<const uint8_t*>(bits) +
        static_cast<size_t>(bottom_up ? rows - 1 - y : y) *
            ((static_cast<size_t>(header.biWidth) * bpp + 31) / 32 * 4);
    uint8_t* dest = out + static_cast<size_t>(y) * header.biWidth * 4;
    for (int x = 0; x < header.biWidth; ++x) {
      DWORD sample = 0;
      memcpy(&sample, row + x * (bpp / 8), bpp / 8);
      dest[x * 4 + 0] = scale_sample((sample & red_mask) >> red_shift, red_mask);
      dest[x * 4 + 1] = scale_sample((sample & green_mask) >> green_shift, green_mask);
      dest[x * 4 + 2] = scale_sample((sample & blue_mask) >> blue_shift, blue_mask);
      dest[x * 4 + 3] = 255;
    }
  }
  // Most DIB sources carry BGRX with a zero alpha byte; an all-zero alpha
  // channel would paste as a fully transparent image.
  bool any_alpha = false;
  for (size_t i = 3; i < rgba->size(); i += 4)
    if ((*rgba)[i]) { any_alpha = true; break; }
  if (!any_alpha)
    for (size_t i = 3; i < rgba->size(); i += 4) (*rgba)[i] = 255;

  *width = header.biWidth;
  *height = rows;
  return true;
}

}  // namespace

bool Clipboard::HasImage() {
  if (!OpenClipboard(nullptr)) return false;
  const bool result = IsClipboardFormatAvailable(CF_DIB) ||
                      IsClipboardFormatAvailable(CF_DIBV5);
  CloseClipboard();
  return result;
}

std::optional<std::string> Clipboard::GetImagePng() {
  if (!OpenClipboard(nullptr)) return std::nullopt;
  std::string png;
  HANDLE data = GetClipboardData(CF_DIB);
  if (!data) data = GetClipboardData(CF_DIBV5);
  const auto* info = data ? static_cast<const BITMAPINFO*>(GlobalLock(data)) : nullptr;
  if (info && info->bmiHeader.biSize >= sizeof(BITMAPINFOHEADER)) {
    // For V5 headers the channel masks live inside the header, so only the
    // legacy layout skips the three DWORD masks that follow it.
    const bool v5_header = info->bmiHeader.biSize >= sizeof(BITMAPV5HEADER);
    const uint8_t* bits = reinterpret_cast<const uint8_t*>(info) +
        info->bmiHeader.biSize +
        (info->bmiHeader.biCompression == BI_BITFIELDS && !v5_header
             ? 3 * sizeof(DWORD)
             : 0) +
        info->bmiHeader.biClrUsed * sizeof(RGBQUAD);
    int width = 0, height = 0;
    std::vector<uint8_t> rgba;
    if (DibToRgba(info, bits, &width, &height, &rgba))
      EncodePng(rgba.data(), width, height, &png);
    else
      LOG_WARN("Clipboard::GetImagePng: unsupported DIB layout (bpp={}, compression={})",
               info->bmiHeader.biBitCount, info->bmiHeader.biCompression);
  }
  if (info) GlobalUnlock(data);
  CloseClipboard();
  if (png.empty()) return std::nullopt;
  return png;
}

bool Clipboard::SetImagePng(const std::string& png, std::string* canonical) {
  int width = 0, height = 0, channels = 0;
  auto* rgba = stbi_load_from_memory(
      reinterpret_cast<const stbi_uc*>(png.data()), static_cast<int>(png.size()),
      &width, &height, &channels, STBI_rgb_alpha);
  if (!rgba || width <= 0 || height <= 0) {
    LOG_WARN("Clipboard::SetImagePng: failed to decode PNG ({} bytes)",
             png.size());
    if (canonical) canonical->clear();
    return false;
  }
  // Normalize through our own encoder so a later GetImagePng() roundtrip
  // reproduces exactly these bytes (clipboard feedback-loop prevention).
  std::string normalized;
  EncodePng(rgba, width, height, &normalized);
  if (canonical) *canonical = normalized;

  // 32bpp bottom-up BI_RGB DIB.
  const size_t pixel_bytes = static_cast<size_t>(width) * height * 4;
  HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE,
                               sizeof(BITMAPINFOHEADER) + pixel_bytes);
  if (!memory) {
    stbi_image_free(rgba);
    return false;
  }
  auto* header = static_cast<BITMAPINFOHEADER*>(GlobalLock(memory));
  if (!header) {
    GlobalFree(memory);
    stbi_image_free(rgba);
    return false;
  }
  *header = {};
  header->biSize = sizeof(BITMAPINFOHEADER);
  header->biWidth = width;
  header->biHeight = height;  // Positive: bottom-up rows.
  header->biPlanes = 1;
  header->biBitCount = 32;
  header->biCompression = BI_RGB;
  header->biSizeImage = static_cast<DWORD>(pixel_bytes);
  auto* pixels = reinterpret_cast<uint8_t*>(header + 1);
  for (int y = 0; y < height; ++y) {
    const uint8_t* src = rgba + static_cast<size_t>(height - 1 - y) * width * 4;
    uint8_t* dest = pixels + static_cast<size_t>(y) * width * 4;
    for (int x = 0; x < width; ++x) {
      dest[x * 4 + 0] = src[x * 4 + 2];  // BGRA from RGBA.
      dest[x * 4 + 1] = src[x * 4 + 1];
      dest[x * 4 + 2] = src[x * 4 + 0];
      dest[x * 4 + 3] = src[x * 4 + 3];
    }
  }
  GlobalUnlock(memory);
  stbi_image_free(rgba);

  // OpenClipboard(NULL) cannot own a clipboard after EmptyClipboard().
  static HWND owner = CreateWindowExW(0, L"STATIC", L"CrossDesk image clipboard",
      0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
  if (!owner || !OpenClipboard(owner)) {
    GlobalFree(memory);
    return false;
  }
  const bool ok = EmptyClipboard() && SetClipboardData(CF_DIB, memory);
  if (!ok) GlobalFree(memory);
  if (ok && !normalized.empty()) {
    // Prefer the original PNG bytes when the consuming application asks for
    // them (registered "PNG" format, favored by Word and other editors).
    HGLOBAL png_memory = GlobalAlloc(GMEM_MOVEABLE, normalized.size() + 1);
    if (png_memory) {
      auto* png_bytes = static_cast<char*>(GlobalLock(png_memory));
      if (png_bytes) {
        memcpy(png_bytes, normalized.data(), normalized.size());
        png_bytes[normalized.size()] = '\0';
        GlobalUnlock(png_memory);
        if (!SetClipboardData(RegisterClipboardFormatW(L"PNG"), png_memory))
          GlobalFree(png_memory);
      } else {
        GlobalFree(png_memory);
      }
    }
  }
  CloseClipboard();
  return ok;
}

namespace platform {

void RunClipboardMonitor(int) {
  WNDCLASSA window_class = {};
  window_class.lpfnWndProc = ClipboardWindowProc;
  window_class.hInstance = GetModuleHandle(nullptr);
  window_class.lpszClassName = kClipboardWindowClass;
  RegisterClassA(&window_class);

  g_clipboard_window = CreateWindowA(
      kClipboardWindowClass, nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
      nullptr, nullptr);
  if (!g_clipboard_window ||
      !AddClipboardFormatListener(g_clipboard_window)) {
    LOG_ERROR("Failed to initialize clipboard monitor window");
    if (g_clipboard_window) DestroyWindow(g_clipboard_window);
    g_clipboard_window = nullptr;
    return;
  }

  LOG_INFO("Clipboard event monitoring started (Windows)");
  MSG message = {};
  while (ClipboardMonitoring()) {
    const BOOL result = GetMessage(&message, nullptr, 0, 0);
    if (result == 0 || result == -1) break;
    TranslateMessage(&message);
    DispatchMessage(&message);
  }

  RemoveClipboardFormatListener(g_clipboard_window);
  DestroyWindow(g_clipboard_window);
  g_clipboard_window = nullptr;
  UnregisterClassA(kClipboardWindowClass, GetModuleHandle(nullptr));
}

void WakeClipboardMonitor() {
  if (g_clipboard_window) PostMessage(g_clipboard_window, WM_QUIT, 0, 0);
}

}  // namespace platform
}  // namespace crossdesk
