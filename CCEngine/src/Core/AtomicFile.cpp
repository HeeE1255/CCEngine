#include "Core/AtomicFile.h"
#include <Windows.h>
#include <algorithm>
#include <atomic>

namespace CCEngine
{
    bool WriteTextFileAtomic(const std::filesystem::path& destination, std::string_view text, std::string& error, bool replaceExisting)
    {
        error.clear();
        if (destination.empty()) { error = "Empty save path"; return false; }
        static std::atomic<unsigned long long> sequence{ 0 };
        struct Temporary
        {
            std::filesystem::path Path;
            HANDLE Handle = INVALID_HANDLE_VALUE;
            bool Owned = false;
            ~Temporary()
            {
                if (Handle != INVALID_HANDLE_VALUE) CloseHandle(Handle);
                if (Owned) DeleteFileW(Path.c_str());
            }
        } temporary;
        auto fail = [&](const char* operation, DWORD code) {
            error = std::string(operation) + " (Windows error " + std::to_string(code) + ")";
            return false;
        };
        // 동일 폴더에 배타적으로 생성한다. 다른 프로세스의 임시 파일을 덮어쓰거나 삭제하지 않는다.
        for (int attempt = 0; attempt < 32; ++attempt)
        {
            temporary.Path = destination;
            temporary.Path += L".ccsave-" + std::to_wstring(GetCurrentProcessId()) + L"-"
                + std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(sequence.fetch_add(1)) + L".tmp";
            temporary.Handle = CreateFileW(temporary.Path.c_str(), GENERIC_WRITE, 0, nullptr,
                CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
            if (temporary.Handle != INVALID_HANDLE_VALUE) { temporary.Owned = true; break; }
            const DWORD code = GetLastError();
            if (code != ERROR_FILE_EXISTS && code != ERROR_ALREADY_EXISTS) return fail("Create staged file failed", code);
        }
        if (!temporary.Owned) return fail("Temporary file collision", ERROR_FILE_EXISTS);
        size_t offset = 0;
        while (offset < text.size())
        {
            const DWORD count = static_cast<DWORD>((std::min)(text.size() - offset, size_t(1024 * 1024)));
            DWORD written = 0;
            if (!WriteFile(temporary.Handle, text.data() + offset, count, &written, nullptr))
                return fail("Write staged file failed", GetLastError());
            if (written == 0) return fail("Write staged file made no progress", ERROR_WRITE_FAULT);
            offset += written;
        }
        if (!FlushFileBuffers(temporary.Handle)) return fail("Flush staged file failed", GetLastError());
        const HANDLE handle = temporary.Handle;
        temporary.Handle = INVALID_HANDLE_VALUE;
        if (!CloseHandle(handle)) return fail("Close staged file failed", GetLastError());
        // 원본을 먼저 지우지 않는다. 게시 실패 시 기존 파일은 그대로 남고 이번 임시 파일만 정리된다.
        if (!MoveFileExW(temporary.Path.c_str(), destination.c_str(),
            MOVEFILE_WRITE_THROUGH | (replaceExisting ? MOVEFILE_REPLACE_EXISTING : 0)))
            return fail("Publish staged file failed", GetLastError());
        temporary.Owned = false;
        return true;
    }
}
