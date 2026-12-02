#include "jarvis/system/everything_ipc.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <cwchar>
#include <mutex>

#if __has_include(<Everything.h>)
#include <Everything.h>
#define JARVIS_HAS_EVERYTHING_SDK 1
#else
#define JARVIS_HAS_EVERYTHING_SDK 0
#endif

namespace jarvis::system {
namespace {

constexpr wchar_t kEverythingWindowClass[] = L"EVERYTHING_TASKBAR_NOTIFICATION";
constexpr ULONG_PTR kEverythingIpcCopyDataQuery2W = 18;
constexpr DWORD kEverythingIpcQuery2RequestFullPathAndName = 0x00000004u;
constexpr std::uint32_t kEverythingIpcFolderFlag = 0x00000001u;

#pragma pack(push, 1)
struct EverythingIpcQuery2Header {
    DWORD reply_hwnd;
    DWORD reply_copydata_message;
    DWORD search_flags;
    DWORD offset;
    DWORD max_results;
    DWORD request_flags;
    DWORD sort_type;
};

struct EverythingIpcList2Header {
    std::uint32_t totfolders;
    std::uint32_t totfiles;
    std::uint32_t totitems;
    std::uint32_t numfolders;
    std::uint32_t numfiles;
    std::uint32_t numitems;
    std::uint32_t offset;
};

struct EverythingIpcItem2 {
    std::uint32_t flags;
    std::uint32_t data_offset;
};
#pragma pack(pop)

static_assert(sizeof(EverythingIpcList2Header) == 28, "EVERYTHING_IPC_LIST2 header must be 28 bytes");
static_assert(sizeof(EverythingIpcItem2) == 8, "EVERYTHING_IPC_ITEM2 must be 8 bytes");

struct IpcReplyContext {
    std::vector<EverythingResult> results;
    std::uint32_t max_results{25};
    bool received{false};
};

LRESULT CALLBACK ipc_reply_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_COPYDATA) {
        auto* ctx = reinterpret_cast<IpcReplyContext*>(
            ::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lparam);
        if (ctx != nullptr && cds != nullptr && cds->lpData != nullptr && cds->cbData > 0) {
            const std::span<const std::uint8_t> payload(
                static_cast<const std::uint8_t*>(cds->lpData),
                static_cast<std::size_t>(cds->cbData));
            ctx->results = EverythingIpc::parse_list2_payload(payload, ctx->max_results);
            ctx->received = true;
            return TRUE;
        }
    }
    return ::DefWindowProcW(hwnd, msg, wparam, lparam);
}

}  // namespace

std::vector<EverythingResult> EverythingIpc::parse_list2_payload(
    std::span<const std::uint8_t> data,
    std::uint32_t max_results) {
    if (max_results == 0 || data.size() < sizeof(EverythingIpcList2Header)) {
        return {};
    }

    EverythingIpcList2Header hdr{};
    std::memcpy(&hdr, data.data(), sizeof(hdr));

    const std::size_t items_offset = (hdr.offset >= sizeof(EverythingIpcList2Header))
        ? static_cast<std::size_t>(hdr.offset)
        : sizeof(EverythingIpcList2Header);
    if (items_offset > data.size()) {
        return {};
    }

    const std::size_t avail_item_bytes = data.size() - items_offset;
    const std::size_t max_possible_items = avail_item_bytes / sizeof(EverythingIpcItem2);
    const std::size_t count = std::min<std::size_t>({
        static_cast<std::size_t>(hdr.numitems),
        static_cast<std::size_t>(max_results),
        max_possible_items,
    });

    std::vector<EverythingResult> results;
    results.reserve(count);

    for (std::size_t i = 0; i < count; ++i) {
        EverythingIpcItem2 item{};
        std::memcpy(
            &item,
            data.data() + items_offset + i * sizeof(EverythingIpcItem2),
            sizeof(item));

        if (item.data_offset >= data.size()) {
            continue;
        }
        const std::size_t byte_avail = data.size() - item.data_offset;
        const std::size_t max_wchars = byte_avail / sizeof(wchar_t);
        if (max_wchars == 0) {
            continue;
        }

        const std::uint8_t* str_bytes = data.data() + item.data_offset;
        std::wstring path;
        if ((reinterpret_cast<std::uintptr_t>(str_bytes) % alignof(wchar_t)) == 0) {
            const auto* wptr = reinterpret_cast<const wchar_t*>(str_bytes);
            const std::size_t len = ::wcsnlen(wptr, max_wchars);
            path.assign(wptr, len);
        } else {
            path.reserve(std::min<std::size_t>(max_wchars, 260));
            for (std::size_t j = 0; j < max_wchars; ++j) {
                wchar_t ch = L'\0';
                std::memcpy(&ch, str_bytes + j * sizeof(wchar_t), sizeof(wchar_t));
                if (ch == L'\0') {
                    break;
                }
                path.push_back(ch);
            }
        }

        if (!path.empty()) {
            results.push_back(EverythingResult{
                std::move(path),
                (item.flags & kEverythingIpcFolderFlag) != 0,
            });
        }
    }

    return results;
}

bool EverythingIpc::is_available() const noexcept {
    return ::FindWindowW(kEverythingWindowClass, nullptr) != nullptr;
}

std::vector<EverythingResult> EverythingIpc::find_files(
    const std::wstring& query,
    std::uint32_t max_results) const {
    if (query.empty() || max_results == 0) {
        return {};
    }

#if JARVIS_HAS_EVERYTHING_SDK
    static std::mutex sdk_mu;
    std::lock_guard<std::mutex> lock(sdk_mu);

    ::Everything_SetSearchW(query.c_str());
    ::Everything_SetMax(max_results);
    ::Everything_SetRequestFlags(EVERYTHING_REQUEST_FULL_PATH_AND_FILE_NAME);
    if (!::Everything_QueryW(TRUE)) {
        return {};
    }

    const DWORD count = std::min<DWORD>(::Everything_GetNumResults(), max_results);
    std::vector<EverythingResult> results;
    results.reserve(count);
    std::wstring buf(1024, L'\0');
    for (DWORD i = 0; i < count; ++i) {
        const DWORD len = ::Everything_GetResultFullPathNameW(
            i, buf.data(), static_cast<DWORD>(buf.size()));
        if (len > 0) {
            results.push_back(EverythingResult{
                std::wstring(buf.data(), len),
                ::Everything_IsFolderResult(i) != FALSE,
            });
        }
    }
    return results;
#else
    HWND everything_hwnd = ::FindWindowW(kEverythingWindowClass, nullptr);
    if (everything_hwnd == nullptr) {
        return {};
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = ipc_reply_wnd_proc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = L"JarvisEverythingReplyClass";
    if (::RegisterClassExW(&wc) == 0 && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return {};
    }

    HWND reply_hwnd = ::CreateWindowExW(
        0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    if (reply_hwnd == nullptr) {
        return {};
    }

    IpcReplyContext ctx{};
    ctx.max_results = max_results;
    ::SetWindowLongPtrW(reply_hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&ctx));

    const std::size_t query_bytes = (query.size() + 1) * sizeof(wchar_t);
    std::vector<std::uint8_t> packet(sizeof(EverythingIpcQuery2Header) + query_bytes);
    EverythingIpcQuery2Header hdr{};
    hdr.reply_hwnd = static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(reply_hwnd));
    hdr.reply_copydata_message = 1;
    hdr.search_flags = 0;
    hdr.offset = 0;
    hdr.max_results = max_results;
    hdr.request_flags = kEverythingIpcQuery2RequestFullPathAndName;
    hdr.sort_type = 0;

    std::memcpy(packet.data(), &hdr, sizeof(hdr));
    std::memcpy(packet.data() + sizeof(hdr), query.c_str(), query_bytes);

    COPYDATASTRUCT cds{};
    cds.dwData = kEverythingIpcCopyDataQuery2W;
    cds.cbData = static_cast<DWORD>(packet.size());
    cds.lpData = packet.data();

    ::SendMessageW(
        everything_hwnd,
        WM_COPYDATA,
        reinterpret_cast<WPARAM>(reply_hwnd),
        reinterpret_cast<LPARAM>(&cds));

    ::DestroyWindow(reply_hwnd);
    return ctx.results;
#endif
}

std::future<std::vector<EverythingResult>> EverythingIpc::find_files_async(
    std::wstring query,
    std::uint32_t max_results) const {
    return std::async(
        std::launch::async,
        [this, q = std::move(query), max_results]() {
            return find_files(q, max_results);
        });
}

}  // namespace jarvis::system
