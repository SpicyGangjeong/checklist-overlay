#include "update.hpp"

#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>

#include <cstdio>
#include <fstream>
#include <vector>
#include "core.hpp"

namespace fs = std::filesystem;
namespace upd {
namespace {
constexpr size_t kMaxExe = 64u << 20, kMaxInfo = 64u << 10;

struct Handle {
  HINTERNET h = nullptr;
  ~Handle() { if (h) WinHttpCloseHandle(h); }
  operator HINTERNET() const { return h; }
};

// 주소의 내용을 파일로 받는다. 인증서 확인과 https 유지는 WinHTTP 기본 동작을 따른다
bool download(const std::string& address, const fs::path& to, size_t max) {
  std::wstring url(address.begin(), address.end());
  URL_COMPONENTSW u{};
  u.dwStructSize = sizeof u;
  u.dwHostNameLength = u.dwUrlPathLength = u.dwExtraInfoLength = (DWORD)-1;
  if (!WinHttpCrackUrl(url.c_str(), 0, 0, &u)) return false;
  std::wstring host(u.lpszHostName, u.dwHostNameLength), path(u.lpszUrlPath, u.dwUrlPathLength + u.dwExtraInfoLength);
  bool tls = u.nScheme == INTERNET_SCHEME_HTTPS;
  if (!tls && host != L"127.0.0.1") return false;  // 암호화하지 않은 주소는 시험용으로 내 PC만 받는다
  Handle s, c, q;
  s.h = WinHttpOpen(L"ChecklistOverlay", tls ? WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY : WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0);
  if (!s.h) return false;
  WinHttpSetTimeouts(s, 10000, 10000, 15000, 30000);
  c.h = WinHttpConnect(s, host.c_str(), u.nPort, 0);
  if (!c.h) return false;
  q.h = WinHttpOpenRequest(c, L"GET", path.c_str(), nullptr, nullptr, nullptr, tls ? WINHTTP_FLAG_SECURE : 0);
  if (!q.h || !WinHttpSendRequest(q, L"Cache-Control: no-cache", (DWORD)-1, nullptr, 0, 0, 0) || !WinHttpReceiveResponse(q, nullptr)) return false;
  DWORD code = 0, n = sizeof code;
  if (!WinHttpQueryHeaders(q, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &code, &n, nullptr) || code != 200) return false;
  std::ofstream f(to, std::ios::binary | std::ios::trunc);
  std::vector<char> b(1 << 16);
  size_t total = 0;
  for (;;) {
    if (!WinHttpReadData(q, b.data(), (DWORD)b.size(), &n)) return false;
    if (!n) break;
    if ((total += n) > max) return false;
    f.write(b.data(), n);
  }
  f.close();
  return (bool)f;
}
}  // namespace

std::string sha256(const fs::path& file) {
  std::ifstream f(file, std::ios::binary);
  if (!f) return "";
  BCRYPT_ALG_HANDLE a = nullptr;
  BCRYPT_HASH_HANDLE h = nullptr;
  unsigned char d[32];
  bool ok = !BCryptOpenAlgorithmProvider(&a, BCRYPT_SHA256_ALGORITHM, nullptr, 0) && !BCryptCreateHash(a, &h, nullptr, 0, nullptr, 0, 0);
  std::vector<char> b(1 << 16);
  while (ok && (f.read(b.data(), b.size()), f.gcount() > 0)) ok = !BCryptHashData(h, (PUCHAR)b.data(), (ULONG)f.gcount(), 0);
  ok = ok && f.eof() && !BCryptFinishHash(h, d, sizeof d, 0);
  if (h) BCryptDestroyHash(h);
  if (a) BCryptCloseAlgorithmProvider(a, 0);
  if (!ok) return "";
  std::string s;
  char x[3];
  for (auto c : d) { std::snprintf(x, 3, "%02x", c); s += x; }
  return s;
}

Result check(const fs::path& work, const std::string& source, const fs::path& exe) {
  Result r;
  auto fail = [&](const wchar_t* e) { r.kind = Result::Failed; r.error = e; return r; };
  std::error_code ec;
  fs::create_directories(work, ec);
  auto info = work / L"latest.json";
  if (!download(source + "/latest.json", info, kMaxInfo)) return fail(L"배포 정보를 받지 못했습니다. 인터넷 연결을 확인해 주세요");
  std::string want;
  {
    std::ifstream f(info, std::ios::binary);
    cl::json j = cl::json::parse(f, nullptr, false);
    if (j.is_object() && j.contains("sha256") && j["sha256"].is_string()) want = j["sha256"];
    if (j.is_object() && j.contains("version") && j["version"].is_string()) r.version = j["version"];
  }
  // version은 주소에 들어가므로 숫자와 점만 받는다
  if (want.size() != 64 || want.find_first_not_of("0123456789abcdef") != std::string::npos ||
      r.version.empty() || r.version.size() > 32 || r.version.find_first_not_of("0123456789.") != std::string::npos)
    return fail(L"배포 정보가 잘못됐습니다");
  auto mine = sha256(exe);
  if (mine.empty()) return fail(L"실행 파일을 읽지 못했습니다");
  if (mine == want) { r.kind = Result::Latest; return r; }

  // 버전마다 경로가 달라서 GitHub 캐시 때문에 예전 exe를 받는 일이 없다
  r.file = work / L"ChecklistOverlay.new.exe";
  if (!download(source + "/v" + r.version + "/ChecklistOverlay.exe", r.file, kMaxExe)) {
    fs::remove(r.file, ec);
    return fail(L"새 버전을 받지 못했습니다");
  }
  if (sha256(r.file) != want) {
    fs::remove(r.file, ec);
    return fail(L"받은 파일의 해시가 맞지 않아 설치하지 않았습니다");
  }
  r.kind = Result::Ready;
  return r;
}

bool install(const fs::path& fresh, const fs::path& exe, std::wstring& error) {
  auto next = exe, old = exe;
  next += L".new";
  old += L".old-" + std::to_wstring(GetTickCount64());
  // 다른 드라이브일 수 있으니 먼저 옆에 복사해 두고 이름만 바꾼다. 실행 중인 exe도 이름은 바꿀 수 있다
  auto want = sha256(fresh);
  if (!CopyFileW(fresh.c_str(), next.c_str(), FALSE) || want.empty() || sha256(next) != want || !MoveFileExW(exe.c_str(), old.c_str(), 0)) {
    DeleteFileW(next.c_str());
    error = L"앱 폴더에 쓸 수 없어 업데이트하지 못했습니다";
    return false;
  }
  std::wstring cmd = L"\"" + exe.wstring() + L"\" --updated";
  STARTUPINFOW si{};
  si.cb = sizeof si;
  PROCESS_INFORMATION pi{};
  if (MoveFileExW(next.c_str(), exe.c_str(), 0)) {
    for (DWORD extra : {(DWORD)CREATE_BREAKAWAY_FROM_JOB, (DWORD)0})
      if (CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS | extra, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        DeleteFileW(fresh.c_str());
        return true;
      }
    DeleteFileW(exe.c_str());
  }
  MoveFileExW(old.c_str(), exe.c_str(), 0);
  DeleteFileW(next.c_str());
  error = L"새 버전을 실행하지 못해 이전 버전으로 되돌렸습니다";
  return false;
}

void clean_old(const fs::path& exe) {
  std::error_code ec;
  auto prefix = exe.filename().wstring() + L".old-";
  for (auto& e : fs::directory_iterator(exe.parent_path(), ec))
    if (e.path().filename().wstring().rfind(prefix, 0) == 0) DeleteFileW(e.path().c_str());  // 아직 쓰는 중이면 다음에 지운다
}
}  // namespace upd
