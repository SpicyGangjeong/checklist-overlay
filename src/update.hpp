// 자동 업데이트: 저장소 release 브랜치의 latest.json에 적힌 해시가 이 exe와 다르면 새 exe로 교체한다.
#pragma once
#include <filesystem>
#include <string>

namespace upd {
inline constexpr const char* kSource = "https://raw.githubusercontent.com/SpicyGangjeong/checklist-overlay/release";

struct Result {
  enum Kind { Latest, Ready, Failed } kind = Failed;
  std::string version;         // Ready: 새 버전
  std::wstring error;          // Failed: 사용자에게 보일 이유
  std::filesystem::path file;  // Ready: 해시까지 확인한 새 exe
};
std::string sha256(const std::filesystem::path& file);  // 소문자 16진수, 실패하면 빈 문자열
Result check(const std::filesystem::path& work, const std::string& source, const std::filesystem::path& exe);
// 실행 중인 exe를 옆으로 옮기고 새 파일을 그 자리에 놓은 뒤 새로 실행한다. 실패하면 되돌린다
bool install(const std::filesystem::path& fresh, const std::filesystem::path& exe, std::wstring& error);
void clean_old(const std::filesystem::path& exe);  // 지난 업데이트가 남긴 파일 정리
}  // namespace upd
