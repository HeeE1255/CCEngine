#pragma once
#include <filesystem>
#include <string>
#include <string_view>

namespace CCEngine
{
    // 하나의 파일 게시만 담당한다. 여러 파일의 트랜잭션이나 meta 복구를 보장하지 않는다.
    bool WriteTextFileAtomic(const std::filesystem::path& destination, std::string_view text, std::string& error, bool replaceExisting = true);
}
