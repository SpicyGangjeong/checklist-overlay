// Windows 화면부: 포커스를 가져가지 않는 오버레이 창, 전역 단축키, 트레이, stdio 중계.
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <d2d1.h>
#include <dwrite.h>
#include <shellapi.h>
#include <shlobj.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <set>
#include <thread>
#include "core.hpp"
#include "update.hpp"

using cl::json;
namespace fs = std::filesystem;

enum { WM_APP_CHANGED = WM_APP + 1, WM_APP_SHOW, WM_APP_TRAY, WM_APP_COMMIT, WM_APP_UPDATE };
enum { T_TOPMOST = 1, T_NOTICE, T_UPDATE };
static const UINT kFirstCheck = 5000, kCheckEvery = 6 * 60 * 60 * 1000;
static const wchar_t kHostClass[] = L"ChecklistOverlayHost", kViewClass[] = L"ChecklistOverlayView";
static HINSTANCE g_inst;

// ---- 문자열, 파일 ----
static std::wstring wide(const std::string& s) {
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w(n, 0);
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
  return w;
}
static std::string utf8(const std::wstring& w) {
  int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
  std::string s(n, 0);
  WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
  return s;
}
static std::wstring exe_path() {
  std::wstring s(32768, 0);
  s.resize(GetModuleFileNameW(nullptr, s.data(), (DWORD)s.size()));
  return s;
}
static fs::path data_dir() {
  wchar_t env[1024];
  DWORD n = GetEnvironmentVariableW(L"CHECKLIST_OVERLAY_DIR", env, 1024);
  fs::path p;
  if (n && n < 1024) p = env;
  else {
    PWSTR w = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &w))) p = w;
    CoTaskMemFree(w);
    p /= L"ChecklistOverlay";
  }
  std::error_code ec;
  fs::create_directories(p, ec);
  return p;
}

// ---- 단축키 ----
struct Hotkey { UINT mod = 0, vk = 0; };
struct KeyDef { const char* key; const wchar_t* label; const wchar_t* hint; UINT vk; };
enum { K_OK, K_PROBLEM, K_SKIP, K_UNDO, K_MODE, K_COUNT };
static const KeyDef kKeys[K_COUNT] = {{"ok", L"정상으로 표시", L"정상", 'Z'}, {"problem", L"문제로 표시", L"문제", 'X'},
                                      {"skip", L"건너뜀", L"건너뜀", 'C'}, {"undo", L"되돌리기", L"되돌리기", 'V'},
                                      {"mode", L"고정/조작 바꾸기", L"조작", 'S'}};
static std::wstring key_name(UINT vk) {
  if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) return std::wstring(1, (wchar_t)vk);
  if (vk >= VK_F1 && vk <= VK_F24) return L"F" + std::to_wstring(vk - VK_F1 + 1);
  UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC) << 16;
  if ((vk >= VK_PRIOR && vk <= VK_DOWN) || vk == VK_INSERT || vk == VK_DELETE) sc |= 1 << 24;
  wchar_t b[64];
  return GetKeyNameTextW(sc, b, 64) ? b : L"키 " + std::to_wstring(vk);
}
static std::wstring mod_name(UINT m) {
  std::wstring s;
  if (m & MOD_CONTROL) s += L"Ctrl+";
  if (m & MOD_ALT) s += L"Alt+";
  if (m & MOD_SHIFT) s += L"Shift+";
  return s;
}
static std::wstring hotkey_name(Hotkey k) { return mod_name(k.mod) + key_name(k.vk); }

// ---- 설정 ----
struct Config {
  fs::path file;
  int port = cl::kDefaultPort;
  std::string token;
  std::array<Hotkey, K_COUNT> keys;
  int opacity = 84;
  bool placed = false, bottom = true;  // bottom: 창 높이가 바뀔 때 아래쪽 끝을 고정
  int x = 0, y = 0;
  bool auto_update = true;
  std::string update_url = upd::kSource;
  std::string list;  // 다시 켰을 때 이어서 볼 목록과 항목
  int item = 0;

  static std::string new_token() {
    unsigned char b[24];
    if (BCryptGenRandom(nullptr, b, sizeof b, BCRYPT_USE_SYSTEM_PREFERRED_RNG)) return "";
    std::string s;
    char h[3];
    for (auto c : b) { std::snprintf(h, 3, "%02x", c); s += h; }
    return s;
  }
  bool load() {  // 파일이 없거나 못 읽으면 기본값. 토큰이 있으면 true
    for (int i = 0; i < K_COUNT; i++) keys[i] = {MOD_ALT | MOD_SHIFT, kKeys[i].vk};
    try {
      std::ifstream f(file, std::ios::binary);
      if (!f) return false;
      json j = json::parse(f);
      port = j.value("port", port);
      if (port < 1 || port > 65535) port = cl::kDefaultPort;
      token = j.value("token", "");
      opacity = std::clamp(j.value("opacity", opacity), 40, 100);
      auto_update = j.value("auto_update", true);
      update_url = j.value("update_url", update_url);
      list = j.value("list", "");
      item = j.value("item", 0);
      if (j.contains("position")) {
        auto& p = j["position"];
        placed = true; x = p.value("x", 0); y = p.value("y", 0); bottom = p.value("bottom", true);
      }
      if (j.contains("hotkeys"))
        for (int i = 0; i < K_COUNT; i++)
          if (j["hotkeys"].contains(kKeys[i].key)) {
            auto& k = j["hotkeys"][kKeys[i].key];
            Hotkey h{k.value("mod", 0u) & (MOD_ALT | MOD_SHIFT | MOD_CONTROL), k.value("vk", 0u)};
            if (h.mod && h.vk && h.vk < 256) keys[i] = h;
          }
    } catch (const std::exception&) {}
    return token.size() >= 32;
  }
  bool save() const {
    json j{{"port", port}, {"token", token}, {"opacity", opacity}, {"auto_update", auto_update}, {"list", list}, {"item", item}};
    if (update_url != upd::kSource) j["update_url"] = update_url;
    if (placed) j["position"] = {{"x", x}, {"y", y}, {"bottom", bottom}};
    for (int i = 0; i < K_COUNT; i++) j["hotkeys"][kKeys[i].key] = {{"mod", keys[i].mod}, {"vk", keys[i].vk}};
    return cl::write_atomic(file, cl::dump(j, 2));
  }
};

// ---- stdio 중계: 에이전트가 실행하면 떠 있는 앱으로 요청을 넘긴다 ----
static bool launch_app() {
  std::wstring cmd = L"\"" + exe_path() + L"\"";
  STARTUPINFOW si{};
  si.cb = sizeof si;
  PROCESS_INFORMATION pi{};
  // 에이전트가 끝날 때 함께 꺼지지 않도록 작업 묶음에서 빼고, 표준 입출력도 물려주지 않는다
  for (DWORD extra : {(DWORD)CREATE_BREAKAWAY_FROM_JOB, (DWORD)0})
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS | extra, nullptr, nullptr, &si, &pi)) {
      CloseHandle(pi.hThread);
      CloseHandle(pi.hProcess);
      return true;
    }
  return false;
}
static bool ensure_app(Config& c) {
  if (c.load() && cl::ping(c.port)) return true;
  if (!launch_app()) return false;
  for (int i = 0; i < 80; i++) {
    Sleep(100);
    if (c.load() && cl::ping(c.port)) return true;
  }
  return false;
}
static int run_stdio() {
  HANDLE in = GetStdHandle(STD_INPUT_HANDLE), out = GetStdHandle(STD_OUTPUT_HANDLE);
  Config c;
  c.file = data_dir() / L"config.json";
  auto write = [&](std::string s) {
    s += "\n";
    size_t p = 0;
    DWORD n;
    while (p < s.size() && WriteFile(out, s.data() + p, (DWORD)(s.size() - p), &n, nullptr)) p += n;
  };
  // 에이전트는 체크리스트를 쓰지 않아도 세션마다 연결한다. 그때마다 창이 뜨지 않도록
  // 연결과 도구 목록은 여기서 답하고, 도구를 부를 때만 앱을 켠다. 빈 목록은 도구 호출이 아니면 쓰이지 않는다.
  cl::Store none{std::filesystem::path()};
  auto handle = [&](const std::string& line) {
    json m = json::parse(line, nullptr, false);
    if (!m.is_object() || !m.contains("method") || m["method"] != "tools/call") {
      auto local = cl::handle_mcp(none, line, nullptr);
      if (!local.body.empty()) write(local.body);
      return;
    }
    cl::Reply r;
    bool sent = c.token.size() && cl::post_stdio(c.port, c.token, line, r);
    if (!sent || r.http == 401) sent = ensure_app(c) && cl::post_stdio(c.port, c.token, line, r);
    if (sent && r.http == 202) return;
    if (sent && r.http != 401 && !r.body.empty()) return write(r.body);
    if (m.contains("id"))
      write(cl::dump({{"jsonrpc", "2.0"}, {"id", m["id"]}, {"error", {{"code", -32603}, {"message", "ChecklistOverlay app is not reachable"}}}}));
  };
  std::string buf;
  char b[8192];
  DWORD n;
  c.load();
  while (ReadFile(in, b, sizeof b, &n, nullptr) && n) {
    buf.append(b, n);
    for (size_t p; (p = buf.find('\n')) != std::string::npos;) {
      std::string line = buf.substr(0, p);
      buf.erase(0, p + 1);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (!line.empty()) handle(line);
    }
  }
  return 0;
}

// ---- 화면 ----
enum Act { A_NONE, A_DRAG, A_TAB, A_ROW, A_MARK, A_NOTE, A_PASTE, A_COPY, A_ARCHIVE, A_PIN, A_OPACITY, A_QUIT };
struct Hit { D2D1_RECT_F r; Act act; int arg = 0; };
struct Undo { std::string list; int item; std::string status, at; };  // item 0은 보관 되돌리기

static const D2D1_COLOR_F kWhite{1, 1, 1, 1}, kGray{.73f, .73f, .75f, 1}, kBlue{.376f, .804f, 1, 1}, kOk{.424f, .796f, .373f, 1},
    kBad{1, .482f, .541f, 1}, kSkip{.63f, .63f, .65f, 1}, kAmber{1, .76f, .3f, 1}, kLine{1, 1, 1, .16f};
static D2D1_COLOR_F status_color(const std::string& s) { return s == "ok" ? kOk : s == "problem" ? kBad : kSkip; }

template <class T> static void release(T*& p) { if (p) { p->Release(); p = nullptr; } }

struct App {
  Config cfg;
  std::unique_ptr<cl::Store> store;
  std::unique_ptr<cl::Server> server;
  HWND host = nullptr, view = nullptr, note_wnd = nullptr, note_edit = nullptr, keys_wnd = nullptr, before_note = nullptr, last_app = nullptr;
  std::vector<cl::List> lists;  // 보관하지 않은 목록의 복사본
  std::set<std::string> known;
  std::string cur;
  std::vector<Undo> undo;
  int sel = 0, now = 0;  // sel: 조작 상태에서 펼친 항목, now: 고정 상태에서 크게 보이는 항목
  bool in_menu = false;
  bool ctl = false, visible = true, server_ok = false;
  std::set<int> dead_keys;
  std::wstring notice;
  float scroll = 0, scroll_max = 0;
  D2D1_RECT_F rows{}, note_rect{}, slider{};
  bool reveal = false;
  std::vector<Hit> hits;
  int hover = -1;
  Act drag = A_NONE;
  POINT drag_off{};
  std::string note_list;
  int note_item = 0;
  bool checking = false, asked = false, told = false;  // asked: 사람이 메뉴에서 확인을 눌렀다
  std::wstring update_state = L"아직 확인하지 않음";
  upd::Result ready;
  UINT taskbar_msg = 0;
  NOTIFYICONDATAW nid{};

  ID2D1Factory* d2d = nullptr;
  IDWriteFactory* dw = nullptr;
  ID2D1DCRenderTarget* rt = nullptr;
  ID2D1SolidColorBrush* brush = nullptr;
  IDWriteTextFormat* fmt[5]{};  // 13, 14, 15, 18 굵게, 13 굵게
  IDWriteInlineObject* dots[5]{};
  HDC mem = nullptr;
  HBITMAP dib = nullptr;
  HGDIOBJ old_bmp = nullptr;
  SIZE dib_size{};
  float scale = 1;
  bool paint = false;
  static constexpr float W = 340;

  // ---- 그리기 도구. paint가 꺼져 있으면 높이만 잰다 ----
  void color(D2D1_COLOR_F c) { brush->SetColor(c); }
  void fill(float l, float t, float r, float b, D2D1_COLOR_F c) {
    if (paint) { color(c); rt->FillRectangle({l, t, r, b}, brush); }
  }
  void frame(D2D1_RECT_F r, D2D1_COLOR_F c) {
    if (paint) { color(c); rt->DrawRectangle({r.left + .5f, r.top + .5f, r.right - .5f, r.bottom - .5f}, brush, 1); }
  }
  // 그린 높이를 돌려준다. one_line이면 넘치는 글을 …로 줄인다
  float text(const std::wstring& s, float x, float y, float w, int f, D2D1_COLOR_F c, bool one_line = false,
             DWRITE_TEXT_ALIGNMENT al = DWRITE_TEXT_ALIGNMENT_LEADING, float* width = nullptr) {
    IDWriteTextLayout* l = nullptr;
    if (FAILED(dw->CreateTextLayout(s.c_str(), (UINT32)s.size(), fmt[f], std::max(w, 1.f), 4000, &l))) return 16;
    l->SetTextAlignment(al);
    if (one_line) {
      l->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
      DWRITE_TRIMMING t{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
      l->SetTrimming(&t, dots[f]);
    }
    DWRITE_TEXT_METRICS m{};
    l->GetMetrics(&m);
    if (width) *width = m.widthIncludingTrailingWhitespace;
    if (paint) { color(c); rt->DrawTextLayout({x, y}, l, brush); }
    l->Release();
    return m.height;
  }
  void hit(D2D1_RECT_F r, Act a, int arg = 0, bool in_rows = false) {
    if (in_rows) { r.top = std::max(r.top, rows.top); r.bottom = std::min(r.bottom, rows.bottom); if (r.top >= r.bottom) return; }
    if (paint && hover == (int)hits.size() && a != A_DRAG && a != A_OPACITY) fill(r.left, r.top, r.right, r.bottom, {1, 1, 1, .1f});
    hits.push_back({r, a, arg});
  }
  float button(const wchar_t* s, float x, float y, Act a, int arg = 0, bool on = false, bool boxed = false, bool in_rows = false) {
    float w = 0;
    bool p = paint;
    paint = false; text(s, 0, 0, 400, 0, kWhite, true, DWRITE_TEXT_ALIGNMENT_LEADING, &w); paint = p;
    D2D1_RECT_F r{x, y, x + w + 20, y + 28};
    if (on) fill(r.left, r.top, r.right, r.bottom, kWhite);
    hit(r, a, arg, in_rows);
    if (boxed) frame(r, {1, 1, 1, .28f});
    text(s, x + 10, y + 5, w + 8, 0, on ? D2D1_COLOR_F{.06f, .06f, .06f, 1} : kWhite, true);
    return r.right;
  }

  // ---- 상태 ----
  const cl::List* list() const {
    for (auto& l : lists) if (l.id == cur) return &l;
    return nullptr;
  }
  const cl::Item* item(const cl::List* l, int id) const {
    if (l) for (auto& i : l->items) if (i.id == id) return &i;
    return nullptr;
  }
  // 보고 있던 항목은 에이전트가 앞쪽을 바꿔도 그대로 둔다. 확인이 끝났으면 그다음 항목으로 간다
  const cl::Item* next_after(const cl::List* l, int id) const {
    if (!l) return nullptr;
    bool past = false;
    for (auto& i : l->items) { if (past && !i.done()) return &i; if (i.id == id) past = true; }
    auto f = l->first_pending();
    return f && f->id != id ? f : nullptr;
  }
  const cl::Item* current(const cl::List* l) const {
    auto i = item(l, now);
    if (i && !i->done()) return i;
    return i ? next_after(l, now) : l ? l->first_pending() : nullptr;
  }
  const cl::Item* target() const {  // 단축키가 표시할 항목: 화면에 크게 보이는 것
    auto l = list();
    if (!l) return nullptr;
    if (ctl) if (auto i = item(l, sel)) return i;
    return current(l);
  }
  void say(const std::wstring& s) { notice = s; SetTimer(host, T_NOTICE, 2500, nullptr); }

  void refresh(bool external) {
    lists.clear();
    for (auto& l : store->snapshot()) if (!l.archived) lists.push_back(l);
    auto l = list();
    const cl::List* fresh = nullptr;
    for (auto& x : lists) if (known.insert(x.id).second) fresh = &x;
    // 확인 중이면 화면을 바꾸지 않고, 볼 것이 없을 때만 새 목록으로 옮긴다
    if (!l || (external && !l->first_pending())) {
      const cl::List* best = nullptr;
      for (auto& x : lists) if (x.first_pending() && (!best || x.rev > best->rev)) best = &x;
      if (!best && !l && !lists.empty()) best = &lists.back();
      if (best && best->id != cur) { cur = best->id; sel = now = 0; scroll = 0; }
      if (!best && !l) cur.clear();
    } else if (external && fresh && fresh->id != cur) {
      say(L"새 목록: " + wide(fresh->title));
    }
    if (external && fresh && !visible) show(true);
    auto c = current(list());
    now = c ? c->id : 0;
    if (ctl && !item(list(), sel)) sel = now;
    if (note_wnd && !item(list(), note_item)) close_note(false);
    draw();
  }

  // ---- 화면 구성. 높이를 돌려준다 ----
  float layout(float max_rows) {
    hits.clear();
    auto l = list();
    float y = 9;
    int n = l ? (int)l->items.size() : 0, done = l ? n - l->count("pending") : 0;
    std::wstring head = l ? wide(l->title) : L"체크리스트";
    if (ctl) hit({0, 0, W, 34}, A_DRAG);
    // 조작 중에는 알림을 제목 자리에 띄운다. 줄을 새로 만들면 단추가 손 밑에서 움직인다
    bool note = ctl && !notice.empty();
    text(note ? notice : head, 12, y, W - (ctl ? 122 : 90), 0, note ? kWhite : kGray, true);
    if (l) text(std::to_wstring(done) + L" / " + std::to_wstring(n), W - (ctl ? 110 : 82), y, 70, 0, kGray, true, DWRITE_TEXT_ALIGNMENT_TRAILING);
    if (ctl) {  // 끄기. 표시한 내용은 그때그때 저장되므로 바로 끈다
      hit({W - 34, 1, W - 1, 32}, A_QUIT);
      if (paint) {
        color(kWhite);
        rt->DrawLine({W - 22, 12}, {W - 13, 21}, brush, 1.3f);
        rt->DrawLine({W - 13, 12}, {W - 22, 21}, brush, 1.3f);
      }
    }
    y += 22;
    if (!ctl) y = pinned(l, y);
    else {
      if (l && !l->ref.empty()) y += text(wide(l->source.empty() ? l->ref : l->source + ", " + l->ref), 12, y, W - 24, 0, kGray, true) + 2;
      y += 5;
    }
    if (l && n) {
      float w = (W - 24 - 2 * (n - 1)) / n;
      if (w >= 2) for (int i = 0; i < n; i++) {
        auto& s = l->items[i].status;
        fill(12 + i * (w + 2), y, 12 + i * (w + 2) + w, y + 4, s == "pending" ? D2D1_COLOR_F{.3f, .3f, .32f, 1} : status_color(s));
      } else {
        fill(12, y, W - 12, y + 4, {.3f, .3f, .32f, 1});
        fill(12, y, 12 + (W - 24) * done / n, y + 4, kOk);
      }
      y += 4;
    }
    y = ctl ? control(l, y + 7, max_rows) : keys_hint(l, y + 7);
    for (auto& w : warnings()) y += text(w, 12, y, W - 24, 0, kAmber) + 6;
    return y;
  }
  std::vector<std::wstring> warnings() {
    std::vector<std::wstring> v;
    if (!server_ok) v.push_back(L"에이전트 연결 꺼짐: 포트 " + std::to_wstring(cfg.port) + L"을 다른 프로그램이 쓰고 있습니다");
    if (!dead_keys.empty() && !keys_wnd) {
      std::wstring s;
      for (int k : dead_keys) s += (s.empty() ? L"" : L", ") + hotkey_name(cfg.keys[k]);
      v.push_back(L"다른 프로그램이 쓰는 단축키: " + s + L". 트레이 메뉴에서 바꿔 주세요");
    }
    if (auto e = store->save_error(); !e.empty()) v.push_back(wide(e));
    return v;
  }
  float pinned(const cl::List* l, float y) {
    std::wstring sub;
    auto i = current(l);
    if (!l) {
      y += text(L"받은 목록이 없습니다", 12, y, W - 24, 3, kWhite) + 3;
      sub = L"에이전트가 보내면 여기에 나타납니다";
    } else if (!i) {
      y += text(L"모두 확인했습니다", 12, y, W - 24, 3, kWhite) + 2;
      std::wstring s = L"정상 " + std::to_wstring(l->count("ok")) + L", 문제 " + std::to_wstring(l->count("problem"));
      if (int k = l->count("skipped")) s += L", 건너뜀 " + std::to_wstring(k);
      y += text(s, 12, y, W - 24, 2, kBlue) + 6;
      int other = 0;
      for (auto& x : lists) other += x.first_pending() != nullptr;
      sub = other ? L"확인할 다른 목록 " + std::to_wstring(other) + L"개" : L"에이전트에게 끝났다고 알려 주세요";
    } else {
      y += text(wide(i->title), 12, y, W - 24, 3, kWhite) + 2;
      if (!i->expect.empty()) y += text(wide(i->expect), 12, y, W - 24, 2, kBlue) + 2;
      if (!i->recheck_reason.empty()) y += text(L"다시 확인: " + wide(i->recheck_reason), 12, y, W - 24, 0, kAmber) + 2;
      y += 4;
      auto next = next_after(l, i->id);
      sub = next ? L"다음: " + wide(next->title) : L"마지막 항목";
    }
    if (!notice.empty()) y += text(notice, 12, y, W - 24, 0, kWhite, true);
    else y += text(sub, 12, y, W - 24, 0, kGray, l != nullptr);
    return y + 8;
  }
  float keys_hint(const cl::List* l, float y) {
    std::vector<int> ks;
    if (l && l->first_pending()) ks = {K_OK, K_PROBLEM, K_SKIP};
    ks.push_back(K_MODE);
    bool same = true;
    for (int k : ks) same = same && cfg.keys[k].mod == cfg.keys[ks[0]].mod;
    std::wstring s = same ? mod_name(cfg.keys[ks[0]].mod) + L"  " : L"";
    for (int k : ks) s += (same ? key_name(cfg.keys[k].vk) : hotkey_name(cfg.keys[k])) + L" " + kKeys[k].hint + L"   ";
    return y + text(s, 12, y, W - 24, 0, kGray) + 9;
  }
  float control(const cl::List* l, float y, float max_rows) {
    fill(0, y, W, y + 1, kLine);
    y += 1;
    if (lists.size() > 1) {  // 탭은 지금 목록 주변으로 최대 3개
      int c = 0, n = (int)lists.size();
      for (int i = 0; i < n; i++) if (lists[i].id == cur) c = i;
      int show = std::min(n, 3), from = std::clamp(c - 1, 0, n - show);
      float x = 0, end = W;
      if (n > 3) {
        hit({0, y, 24, y + 32}, A_TAB, std::max(c - 1, 0)); text(L"‹", 0, y + 6, 24, 1, c ? kWhite : kSkip, true, DWRITE_TEXT_ALIGNMENT_CENTER);
        hit({W - 24, y, W, y + 32}, A_TAB, std::min(c + 1, n - 1)); text(L"›", W - 24, y + 6, 24, 1, c < n - 1 ? kWhite : kSkip, true, DWRITE_TEXT_ALIGNMENT_CENTER);
        x = 24; end = W - 24;
      }
      float w = (end - x) / show;
      for (int i = from; i < from + show; i++, x += w) {
        hit({x, y, x + w, y + 32}, A_TAB, i);
        text(wide(lists[i].title), x + 8, y + 7, w - 16, 0, i == c ? kWhite : kGray, true, DWRITE_TEXT_ALIGNMENT_CENTER);
        if (i == c) fill(x, y + 30, x + w, y + 32, kBlue);
      }
      y += 32;
      fill(0, y, W, y + 1, kLine);
      y += 1;
    }
    if (l) y = item_rows(l, y, max_rows);
    else y += 8 + text(L"받은 목록이 없습니다. - [ ] 로 시작하는 목록을 복사한 뒤 붙여넣기를 눌러도 됩니다.", 12, y + 8, W - 24, 1, kGray) + 8;
    fill(0, y, W, y + 1, kLine);
    y += 1;
    float x = button(L"붙여넣기", 2, y + 2, A_PASTE);
    if (l) { x = button(L"결과 복사", x, y + 2, A_COPY); x = button(L"보관", x, y + 2, A_ARCHIVE); }
    button(L"고정", W - 48, y + 2, A_PIN);
    y += 32;
    text(L"불투명도", 12, y + 4, 60, 0, kGray, true);
    slider = {78, y, W - 58, y + 26};
    hit(slider, A_OPACITY);
    float mid = y + 13, k = slider.left + (slider.right - slider.left) * (cfg.opacity - 40) / 60.f;
    fill(slider.left, mid - 1.5f, slider.right, mid + 1.5f, {.4f, .4f, .42f, 1});
    fill(slider.left, mid - 1.5f, k, mid + 1.5f, kBlue);
    if (paint) { color(kBlue); rt->FillEllipse({{k, mid}, 7, 7}, brush); }
    text(std::to_wstring(cfg.opacity) + L"%", W - 52, y + 4, 40, 0, kGray, true, DWRITE_TEXT_ALIGNMENT_TRAILING);
    return y + 32;
  }
  float item_rows(const cl::List* l, float top, float max_rows) {
    // 먼저 전체 높이를 재고, 정해진 높이 안에서 잘라 그린다
    bool p = paint;
    float sel_top = 0, sel_bottom = 0;
    auto run = [&](float y) {
      std::string g;
      for (auto& i : l->items) {
        if (i.group != g) { g = i.group; if (!g.empty()) y += 8 + text(wide(g), 12, y + 8, W - 24, 0, kGray, true); }
        bool open = i.id == sel;
        float t = y;
        D2D1_RECT_F r{0, t, W, t};
        auto body = [&](float yy) {
          yy += 6;
          yy += text(wide(i.title), 30, yy, W - 44, 1, kWhite);
          std::wstring s = wide(i.expect);
          if (i.done()) {
            std::wstring st = i.status == "ok" ? L"정상" : i.status == "problem" ? L"문제" : L"건너뜀";
            if (i.checked_at.size() >= 16) st += L" " + wide(i.checked_at.substr(11, 5));
            s += s.empty() ? st : L" (" + st + L")";
          } else if (!i.recheck_reason.empty()) s += (s.empty() ? L"" : L"  ") + (L"다시 확인: " + wide(i.recheck_reason));
          if (!s.empty()) yy += text(s, 30, yy + 1, W - 44, 0, kGray) + 1;
          if (!i.note.empty() && !open) yy += text(wide(i.note), 30, yy + 1, W - 44, 0, kBad) + 1;
          return yy + 6;
        };
        bool q = paint;
        paint = false; r.bottom = body(t); paint = q;
        float full = r.bottom + (open ? 72 : 0);
        if (open) { fill(0, t, W, full, {1, 1, 1, .08f}); sel_top = t; sel_bottom = full; }
        bool seen = !paint || (full > rows.top && t < rows.bottom);
        hit(r, A_ROW, i.id, true);
        if (paint && seen) {
          body(t);
          D2D1_ELLIPSE e{{17, t + 16}, 4.5f, 4.5f};
          if (i.done()) { color(status_color(i.status)); rt->FillEllipse(e, brush); }
          else { color(kSkip); rt->DrawEllipse(e, brush, 1); }
        }
        if (open) {
          float x = 30, by = r.bottom;
          x = button(L"정상", x, by, A_MARK, 1, i.status == "ok", true, true) + 4;
          x = button(L"문제", x, by, A_MARK, 2, i.status == "problem", true, true) + 4;
          button(L"건너뜀", x, by, A_MARK, 3, i.status == "skipped", true, true);
          note_rect = {30, by + 34, W - 12, by + 62};
          fill(note_rect.left, note_rect.top, note_rect.right, note_rect.bottom, {0, 0, 0, 1});
          hit(note_rect, A_NOTE, i.id, true);
          frame(note_rect, {1, 1, 1, .3f});
          text(i.note.empty() ? L"메모" : wide(i.note), 38, by + 39, W - 60, 0, i.note.empty() ? kSkip : kWhite, true);
        }
        y = full;
      }
      return y;
    };
    size_t keep = hits.size();
    paint = false;
    rows = {0, -1e6f, W, 1e6f};
    float total = run(0);
    hits.resize(keep);
    float h = std::min(total, max_rows);
    scroll_max = total - h;
    if (reveal) {
      if (sel_bottom - scroll > h) scroll = sel_bottom - h;
      if (sel_top - scroll < 0) scroll = sel_top;
    }
    scroll = std::clamp(scroll, 0.f, scroll_max);
    paint = p;
    rows = {0, top, W, top + h};
    if (paint) rt->PushAxisAlignedClip(rows, D2D1_ANTIALIAS_MODE_ALIASED);
    run(top - scroll);
    if (paint) {
      if (scroll_max > 0) {
        float b = std::max(24.f, h * h / total), y = top + (h - b) * scroll / scroll_max;
        fill(W - 4, y, W - 1, y + b, {1, 1, 1, .35f});
      }
      rt->PopAxisAlignedClip();
      reveal = false;
    }
    return top + h;
  }

  // ---- 창에 반영 ----
  RECT work_area(POINT p) {
    MONITORINFO mi{};
    mi.cbSize = sizeof mi;
    GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), &mi);
    return mi.rcWork;
  }
  POINT anchor() { return {cfg.x, cfg.y - (cfg.bottom ? 1 : 0)}; }
  bool make_target() {
    if (rt) return true;
    // 가끔 작게 그리는 창이라 GPU를 쓰지 않는다. 뒤에서 도는 게임과 다투지 않게 한다
    auto p = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
    if (FAILED(d2d->CreateDCRenderTarget(&p, &rt))) return false;
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    return SUCCEEDED(rt->CreateSolidColorBrush(kWhite, &brush));
  }
  void draw() {
    if (!visible || !make_target()) return;
    if (!cfg.placed) {
      RECT a = work_area({0, 0});
      cfg.x = a.left + 18; cfg.y = a.bottom - 18; cfg.bottom = true; cfg.placed = true;
    }
    RECT a = work_area(anchor());
    float max_rows = std::clamp((a.bottom - a.top) / scale - 220, 90.f, 300.f);
    paint = false;
    float h = layout(max_rows);
    SIZE sz{(LONG)std::ceil(W * scale), (LONG)std::ceil(h * scale)};
    if (!dib || sz.cx != dib_size.cx || sz.cy != dib_size.cy) {
      BITMAPINFO bi{};
      bi.bmiHeader = {sizeof(BITMAPINFOHEADER), sz.cx, -sz.cy, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
      void* bits;
      HBITMAP nb = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
      if (!nb) return;
      if (!mem) mem = CreateCompatibleDC(nullptr);
      HGDIOBJ o = SelectObject(mem, nb);
      if (!old_bmp) old_bmp = o;
      if (dib) DeleteObject(dib);
      dib = nb; dib_size = sz;
    }
    RECT rc{0, 0, sz.cx, sz.cy};
    if (FAILED(rt->BindDC(mem, &rc))) return;
    paint = true;
    rt->BeginDraw();
    rt->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale));
    float al = cfg.opacity / 100.f;
    if (ctl) al = std::max(al, .94f);
    rt->Clear(D2D1_COLOR_F{.04f, .04f, .043f, al});
    layout(max_rows);
    if (ctl) frame({0, 0, sz.cx / scale, sz.cy / scale}, kBlue);
    paint = false;
    if (rt->EndDraw() == (HRESULT)D2DERR_RECREATE_TARGET) {
      release(brush); release(rt);
      PostMessageW(host, WM_APP_CHANGED, 1, 0);
      return;
    }
    GdiFlush();
    POINT pos{std::clamp<LONG>(cfg.x, a.left, std::max(a.left, a.right - sz.cx)), cfg.bottom ? cfg.y - sz.cy : cfg.y};
    pos.y = std::clamp<LONG>(pos.y, a.top, std::max(a.top, a.bottom - sz.cy));
    POINT src{0, 0};
    BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(view, nullptr, &pos, &sz, mem, &src, 0, &bf, ULW_ALPHA);
  }
  void set_scale(UINT dpi) {
    scale = dpi / 96.f;
  }
  void show(bool on) {
    visible = on;
    if (on) draw();
    ShowWindow(view, on ? SW_SHOWNOACTIVATE : SW_HIDE);
  }
  void set_ctl(bool on) {
    if (on && !visible) show(true);
    if (ctl == on) return;
    ctl = on;
    if (!on) close_note(true);
    // 고정 상태에서는 클릭이 창을 통과한다
    LONG_PTR ex = GetWindowLongPtrW(view, GWL_EXSTYLE);
    SetWindowLongPtrW(view, GWL_EXSTYLE, on ? ex & ~WS_EX_TRANSPARENT : ex | WS_EX_TRANSPARENT);
    hover = -1;
    drag = A_NONE;
    if (on) { sel = now; scroll = 0; reveal = true; }
    draw();
  }

  // ---- 동작 ----
  void mark(const cl::Item* i, const std::string& status, bool advance) {
    auto l = list();
    if (!l || !i) return say(L"확인할 항목이 없습니다"), draw();
    undo.push_back({l->id, i->id, i->status, i->checked_at});
    if (undo.size() > 100) undo.erase(undo.begin());
    std::wstring what = (status == "ok" ? L"정상: " : status == "problem" ? L"문제: " : status == "skipped" ? L"건너뜀: " : L"표시 지움: ") + wide(i->title);
    int id = i->id;
    std::string lid = l->id;
    store->mark(lid, id, status);
    say(what);
    refresh(false);
    if (advance && ctl) {
      auto n = next_after(list(), id);
      sel = now = n ? n->id : 0;
      reveal = true;
      draw();
    }
  }
  void do_undo() {
    if (undo.empty()) return say(L"되돌릴 것이 없습니다"), draw();
    Undo u = undo.back();
    undo.pop_back();
    try {
      if (!u.item) store->archive({{"list_id", u.list}, {"archived", false}});
      else store->mark(u.list, u.item, u.status, u.at);
    } catch (const cl::ApiError&) {}
    cur = u.list;
    sel = now = u.item;
    reveal = true;
    say(u.item ? L"되돌렸습니다" : L"보관을 되돌렸습니다");
    refresh(false);
  }
  void on_hotkey(int k) {
    if (k == K_MODE) return set_ctl(!ctl);
    if (!visible) return;  // 안 보이는 창에 실수로 표시하지 않는다
    if (k == K_UNDO) return do_undo();
    mark(target(), k == K_OK ? "ok" : k == K_PROBLEM ? "problem" : "skipped", true);
  }
  void paste() {
    std::wstring w;
    if (OpenClipboard(host)) {
      if (HANDLE h = GetClipboardData(CF_UNICODETEXT))
        if (auto p = (const wchar_t*)GlobalLock(h)) { w = p; GlobalUnlock(h); }
      CloseClipboard();
    }
    cl::List l;
    l.items = cl::parse_markdown(utf8(w));
    if (l.items.empty()) return say(L"복사한 글에 - [ ] 로 시작하는 줄이 없습니다"), draw();
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t b[64];
    swprintf(b, 64, L"붙여넣은 목록 %02d:%02d", t.wHour, t.wMinute);
    l.title = utf8(b);
    try {
      cur = store->add_list(std::move(l));
      known.insert(cur);
      sel = now = 0; scroll = 0;
      say(L"목록을 만들었습니다");
    } catch (const cl::ApiError&) { say(L"목록이 너무 많습니다. 몇 개를 보관해 주세요"); }
    refresh(false);
  }
  bool copy(const std::wstring& s) {
    if (!OpenClipboard(host)) return false;
    EmptyClipboard();
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (s.size() + 1) * sizeof(wchar_t));
    bool ok = false;
    if (h) {
      memcpy(GlobalLock(h), s.c_str(), (s.size() + 1) * sizeof(wchar_t));
      GlobalUnlock(h);
      ok = SetClipboardData(CF_UNICODETEXT, h) != nullptr;
      if (!ok) GlobalFree(h);
    }
    CloseClipboard();
    return ok;
  }
  void act(const Hit& h) {
    auto l = list();
    switch (h.act) {
      case A_TAB:
        if (h.arg >= 0 && h.arg < (int)lists.size() && lists[h.arg].id != cur) {
          cur = lists[h.arg].id;
          now = 0;
          auto i = current(list());
          sel = now = i ? i->id : 0; scroll = 0; reveal = true;
        }
        break;
      case A_ROW: sel = sel == h.arg ? 0 : h.arg; reveal = true; break;
      case A_MARK: {
        auto i = item(l, sel);
        const char* s[] = {"", "ok", "problem", "skipped"};
        if (i) mark(i, i->status == s[h.arg] ? "pending" : s[h.arg], false);
        return;
      }
      case A_NOTE: return open_note(h.arg);
      case A_PASTE: return paste();
      case A_COPY: if (l) { std::string t = cl::to_markdown(*l); say(copy(wide(t)) ? L"결과를 복사했습니다" : L"복사하지 못했습니다. 다시 눌러 주세요"); } break;
      case A_ARCHIVE:
        if (l) {
          std::string id = l->id;
          undo.push_back({id, 0, "", ""});
          store->archive({{"list_id", id}});
          sel = now = 0; scroll = 0;
          say(L"보관했습니다. " + hotkey_name(cfg.keys[K_UNDO]) + L"로 되돌립니다");
          return refresh(false);
        }
        break;
      case A_PIN: return set_ctl(false);
      case A_QUIT: PostMessageW(host, WM_CLOSE, 0, 0); return;
      default: return;
    }
    draw();
  }

  // ---- 메모: 글을 쓸 때만 포커스를 받고 끝나면 돌려준다 ----
  void open_note(int id);
  void close_note(bool save) {
    if (!note_wnd) return;
    HWND w = note_wnd;
    note_wnd = nullptr;
    int n = GetWindowTextLengthW(note_edit);
    std::wstring s(n + 1, 0);
    s.resize(GetWindowTextW(note_edit, s.data(), n + 1));
    bool ours = GetForegroundWindow() == w;
    if (ours && before_note && IsWindow(before_note)) SetForegroundWindow(before_note);
    DestroyWindow(w);
    if (save) store->set_note(note_list, note_item, utf8(s));
    refresh(false);
  }

  // ---- 자동 업데이트 ----
  void check_update(bool by_user) {
    asked = asked || by_user;
    if (by_user) { say(L"업데이트를 확인하고 있습니다"); draw(); }
    if (checking || ready.kind == upd::Result::Ready) return;
    checking = true;
    HWND h = host;
    auto work = cfg.file.parent_path() / L"update";
    std::thread([h, work, repo = cfg.update_url] {
      auto* r = new upd::Result;
      try { *r = upd::check(work, repo, exe_path()); }
      catch (const std::exception&) { r->kind = upd::Result::Failed; r->error = L"업데이트를 확인하지 못했습니다"; }
      if (!PostMessageW(h, WM_APP_UPDATE, 0, (LPARAM)r)) delete r;
    }).detach();
  }
  void on_update(upd::Result r) {
    checking = false;
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t b[16];
    swprintf(b, 16, L"%02d:%02d", t.wHour, t.wMinute);
    if (r.kind == upd::Result::Ready) { ready = std::move(r); update_state = wide(ready.version) + L" 설치 대기 중"; return try_install(); }
    bool ok = r.kind == upd::Result::Latest;
    update_state = ok ? std::wstring(L"최신 버전 (") + b + L" 확인)" : r.error;
    // 저절로 확인하다 실패한 것은 한 번만 알린다. 이유는 트레이 메뉴에 남는다
    if (asked || (!ok && !told)) { say(ok ? L"최신 버전입니다" : L"업데이트 실패: " + r.error); draw(); }
    told = told || !ok;
    asked = false;
  }
  // 창을 조작하거나 글을 쓰는 중에는 다시 켜지 않고 고정 상태가 될 때까지 기다린다
  void try_install() {
    if (ready.kind != upd::Result::Ready || ctl || note_wnd || keys_wnd || in_menu || drag != A_NONE) return;
    remember_place();
    cfg.save();
    std::wstring e;
    if (upd::install(ready.file, exe_path(), e)) { DestroyWindow(host); return; }
    ready = {};
    update_state = e;
    if (!told || asked) { say(e); draw(); }
    told = true;
    asked = false;
  }
  void remember_place() { cfg.list = cur; cfg.item = now; }

  // ---- 단축키 ----
  void register_keys(bool on) {
    for (int i = 0; i < K_COUNT; i++) UnregisterHotKey(host, i + 1);
    dead_keys.clear();
    if (on) for (int i = 0; i < K_COUNT; i++)
      if (!RegisterHotKey(host, i + 1, cfg.keys[i].mod | MOD_NOREPEAT, cfg.keys[i].vk)) dead_keys.insert(i);
  }
  void open_keys();

  // ---- 트레이 ----
  // 트레이를 누르면 작업 표시줄이 포커스를 가져간다. 그 전에 쓰던 프로그램을 기억했다가 돌려준다
  void remember_app() {
    HWND f = GetForegroundWindow();
    DWORD pid = 0;
    GetWindowThreadProcessId(f, &pid);
    wchar_t c[64] = L"";
    GetClassNameW(f, c, 64);
    if (f && pid != GetCurrentProcessId() && !wcsstr(c, L"Tray") && !wcsstr(c, L"NotifyIcon")) last_app = f;
  }
  void return_focus() { if (last_app && IsWindowVisible(last_app)) SetForegroundWindow(last_app); }
  void tray(bool add) {
    nid.cbSize = sizeof nid;
    nid.hWnd = host;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_APP_TRAY;
    if (!nid.hIcon) nid.hIcon = (HICON)LoadImageW(g_inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    lstrcpynW(nid.szTip, L"체크리스트 오버레이", 128);
    Shell_NotifyIconW(add ? NIM_ADD : NIM_DELETE, &nid);
  }
  bool autostart(int set = -1) {
    const wchar_t* key = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    std::wstring v = L"\"" + exe_path() + L"\"";
    if (set == 1) RegSetKeyValueW(HKEY_CURRENT_USER, key, L"ChecklistOverlay", REG_SZ, v.c_str(), (DWORD)((v.size() + 1) * 2));
    if (set == 0) RegDeleteKeyValueW(HKEY_CURRENT_USER, key, L"ChecklistOverlay");
    return RegGetValueW(HKEY_CURRENT_USER, key, L"ChecklistOverlay", RRF_RT_REG_SZ, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
  }
  void menu() {
    enum { M_CTL = 1, M_SHOW, M_KEYS, M_CODEX, M_CLAUDE, M_JSON, M_HTTP, M_AUTO, M_FOLDER, M_QUIT, M_UPDATE, M_UPDATE_AUTO, M_RESTORE = 100 };
    HMENU m = CreatePopupMenu(), c = CreatePopupMenu(), r = CreatePopupMenu(), u = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, M_CTL, ctl ? L"고정하기" : L"조작하기");
    AppendMenuW(m, MF_STRING, M_SHOW, visible ? L"오버레이 숨기기" : L"오버레이 보이기");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(c, MF_STRING, M_CODEX, L"Codex 연결 명령 복사");
    AppendMenuW(c, MF_STRING, M_CLAUDE, L"Claude Code 연결 명령 복사");
    AppendMenuW(c, MF_STRING, M_JSON, L"다른 에이전트용 JSON 설정 복사");
    AppendMenuW(c, MF_STRING, M_HTTP, L"HTTP 주소와 토큰 복사");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)c, L"에이전트 연결");
    std::vector<std::string> ids;
    auto all = store->snapshot();
    for (auto it = all.rbegin(); it != all.rend() && ids.size() < 10; ++it) if (it->archived) {
      std::wstring t = wide(it->title), e;
      for (auto ch : t) { e += ch; if (ch == L'&') e += L'&'; }
      AppendMenuW(r, MF_STRING, M_RESTORE + ids.size(), e.c_str());
      ids.push_back(it->id);
    }
    AppendMenuW(m, MF_POPUP | (ids.empty() ? MF_GRAYED : 0), (UINT_PTR)r, L"보관한 목록 다시 열기");
    AppendMenuW(m, MF_STRING, M_KEYS, L"단축키 바꾸기...");
    AppendMenuW(m, MF_STRING | (autostart() ? MF_CHECKED : 0), M_AUTO, L"Windows 시작할 때 실행");
    AppendMenuW(u, MF_STRING | MF_GRAYED, 0, (L"현재 " + wide(cl::kVersion) + L", " + update_state).c_str());
    AppendMenuW(u, MF_STRING, M_UPDATE, L"지금 확인");
    AppendMenuW(u, MF_STRING | (cfg.auto_update ? MF_CHECKED : 0), M_UPDATE_AUTO, L"자동으로 업데이트");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)u, L"업데이트");
    AppendMenuW(m, MF_STRING, M_FOLDER, L"저장 폴더 열기");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, M_QUIT, L"종료");
    POINT p;
    GetCursorPos(&p);
    SetForegroundWindow(host);
    in_menu = true;
    int id = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, host, nullptr);
    in_menu = false;
    PostMessageW(host, WM_NULL, 0, 0);
    DestroyMenu(m);
    if (id != M_KEYS && id != M_FOLDER) return_focus();
    std::wstring exe = L"\"" + exe_path() + L"\"";
    auto copied = [&](const std::wstring& s, const wchar_t* what) { say(copy(s) ? what : L"복사하지 못했습니다. 다시 눌러 주세요"); draw(); };
    switch (id) {
      case M_CTL: set_ctl(!ctl); break;
      case M_SHOW: if (visible) set_ctl(false); show(!visible); break;
      case M_KEYS: open_keys(); break;
      case M_CODEX: copied(L"codex mcp add checklist -- " + exe + L" mcp-stdio", L"터미널에 붙여넣어 실행해 주세요"); break;
      case M_CLAUDE: copied(L"claude mcp add --scope user checklist -- " + exe + L" mcp-stdio", L"터미널에 붙여넣어 실행해 주세요"); break;
      case M_JSON: {
        json j{{"mcpServers", {{"checklist", {{"command", utf8(exe_path())}, {"args", json::array({"mcp-stdio"})}}}}}};
        copied(wide(cl::dump(j, 2)), L"JSON 설정을 복사했습니다");
        break;
      }
      case M_HTTP: {
        std::string u = "http://127.0.0.1:" + std::to_string(cfg.port);
        copied(wide("MCP: " + u + "/mcp\r\nREST: " + u + "/api/lists\r\nAuthorization: Bearer " + cfg.token), L"주소와 토큰을 복사했습니다");
        break;
      }
      case M_AUTO: autostart(!autostart()); break;
      case M_FOLDER: ShellExecuteW(nullptr, L"open", cfg.file.parent_path().c_str(), nullptr, nullptr, SW_SHOWNORMAL); break;
      case M_UPDATE: check_update(true); break;
      case M_UPDATE_AUTO: cfg.auto_update = !cfg.auto_update; cfg.save(); if (cfg.auto_update) check_update(true); break;
      case M_QUIT: DestroyWindow(host); break;
      default:
        if (id >= M_RESTORE && id < M_RESTORE + (int)ids.size()) {
          store->archive({{"list_id", ids[id - M_RESTORE]}, {"archived", false}});
          cur = ids[id - M_RESTORE]; sel = now = 0; scroll = 0;
          if (!visible) show(true);
          refresh(false);
        }
    }
  }

  // ---- 마우스 ----
  int hit_at(LPARAM lp) {
    float x = GET_X_LPARAM(lp) / scale, y = GET_Y_LPARAM(lp) / scale;
    for (int i = (int)hits.size() - 1; i >= 0; i--) {
      auto& r = hits[i].r;
      if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) return i;
    }
    return -1;
  }
  void slide(LPARAM lp) {
    float t = (GET_X_LPARAM(lp) / scale - slider.left) / (slider.right - slider.left);
    cfg.opacity = std::clamp((int)std::lround(40 + 60 * t), 40, 100);
    draw();
  }
  void move_to(POINT p, bool end) {
    RECT r;
    GetWindowRect(view, &r);
    int w = r.right - r.left, h = r.bottom - r.top, x = p.x - drag_off.x, y = p.y - drag_off.y;
    RECT a = work_area(p);
    x = std::clamp<int>(x, a.left, std::max<int>(a.left, a.right - w));
    y = std::clamp<int>(y, a.top, std::max<int>(a.top, a.bottom - h));
    SetWindowPos(view, HWND_TOPMOST, x, y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
    // 화면 아래쪽에 두면 아래 끝을, 위쪽에 두면 위 끝을 고정한다
    cfg.bottom = y + h / 2 > (a.top + a.bottom) / 2;
    cfg.x = x;
    cfg.y = cfg.bottom ? y + h : y;
    if (end) { set_scale(GetDpiForWindow(view)); cfg.save(); draw(); }
  }
};
static App g;

// ---- 메모 입력창 ----
static LRESULT CALLBACK note_edit_proc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
  // 한글 조합이 끝난 글자까지 들어온 뒤에 저장하도록 한 박자 늦춘다
  if (m == WM_KEYDOWN && w == VK_RETURN) { PostMessageW(GetParent(h), WM_APP_COMMIT, 1, 0); return 0; }
  if (m == WM_KEYDOWN && w == VK_ESCAPE) { PostMessageW(GetParent(h), WM_APP_COMMIT, 0, 0); return 0; }
  if (m == WM_CHAR && (w == '\r' || w == 27)) return 0;
  return DefSubclassProc(h, m, w, l);
}
static LRESULT CALLBACK note_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_APP_COMMIT) { g.close_note(w != 0); return 0; }
  if (m == WM_ACTIVATE && LOWORD(w) == WA_INACTIVE && g.note_wnd == h) { g.before_note = nullptr; PostMessageW(h, WM_APP_COMMIT, 1, 0); return 0; }
  if (m == WM_CTLCOLOREDIT) { SetTextColor((HDC)w, RGB(255, 255, 255)); SetBkColor((HDC)w, 0); return (LRESULT)GetStockObject(BLACK_BRUSH); }
  return DefWindowProcW(h, m, w, l);
}
static HFONT ui_font(float scale) {
  static HFONT f;
  static float s;
  if (!f || s != scale) {
    if (f) DeleteObject(f);
    f = CreateFontW(-(int)std::lround(13 * scale), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Malgun Gothic");
    s = scale;
  }
  return f;
}
void App::open_note(int id) {
  auto i = item(list(), id);
  if (!i || note_wnd) return;
  note_list = cur;
  note_item = id;
  before_note = GetForegroundWindow();
  RECT v;
  GetWindowRect(view, &v);
  float top = std::clamp(note_rect.top, rows.top, std::max(rows.top, rows.bottom - 28));
  int x = v.left + (int)(note_rect.left * scale), y = v.top + (int)(top * scale);
  int w = (int)((note_rect.right - note_rect.left) * scale), h = (int)(28 * scale);
  HWND n = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"ChecklistOverlayNote", L"메모", WS_POPUP | WS_BORDER, x, y, w, h, host, nullptr, g_inst, nullptr);
  if (!n) return;
  RECT c;
  GetClientRect(n, &c);
  int pad = (int)(4 * scale), eh = (int)(18 * scale);
  note_edit = CreateWindowExW(0, L"EDIT", wide(i->note).c_str(), WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, pad * 2 - 1, (c.bottom - eh) / 2, c.right - pad * 3, eh, n, nullptr, g_inst, nullptr);
  SendMessageW(note_edit, WM_SETFONT, (WPARAM)ui_font(scale), 0);
  SendMessageW(note_edit, EM_LIMITTEXT, 500, 0);
  SendMessageW(note_edit, EM_SETSEL, 0, -1);
  SetWindowSubclass(note_edit, note_edit_proc, 1, 0);
  note_wnd = n;
  ShowWindow(n, SW_SHOW);
  SetForegroundWindow(n);
  SetFocus(note_edit);
}

// ---- 단축키 설정창 ----
static LRESULT CALLBACK keys_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_COMMAND && LOWORD(w) == IDCANCEL) { DestroyWindow(h); return 0; }
  if (m == WM_COMMAND && LOWORD(w) == IDOK) {
    std::array<Hotkey, K_COUNT> k;
    std::set<std::pair<UINT, UINT>> seen;
    for (int i = 0; i < K_COUNT; i++) {
      WORD v = (WORD)SendDlgItemMessageW(h, 100 + i, HKM_GETHOTKEY, 0, 0);
      BYTE f = HIBYTE(v);
      k[i] = {(f & HOTKEYF_ALT ? MOD_ALT : 0u) | (f & HOTKEYF_CONTROL ? MOD_CONTROL : 0u) | (f & HOTKEYF_SHIFT ? MOD_SHIFT : 0u), LOBYTE(v)};
      const wchar_t* e = !k[i].vk ? L"비어 있는 단축키가 있습니다." : !(k[i].mod & (MOD_ALT | MOD_CONTROL)) ? L"Ctrl이나 Alt를 함께 눌러 주세요." :
                         !seen.insert({k[i].mod, k[i].vk}).second ? L"같은 단축키가 두 번 있습니다." : nullptr;
      if (e) { MessageBoxW(h, (std::wstring(kKeys[i].label) + L": " + e).c_str(), L"단축키 바꾸기", MB_OK | MB_ICONWARNING); return 0; }
    }
    auto old = g.cfg.keys;
    g.cfg.keys = k;
    g.register_keys(true);
    if (!g.dead_keys.empty()) {
      std::wstring s;
      for (int i : g.dead_keys) s += hotkey_name(k[i]) + L"\n";
      g.cfg.keys = old;
      g.register_keys(false);
      MessageBoxW(h, (L"다른 프로그램이 이미 쓰고 있습니다.\n\n" + s).c_str(), L"단축키 바꾸기", MB_OK | MB_ICONWARNING);
      return 0;
    }
    g.cfg.save();
    DestroyWindow(h);
    return 0;
  }
  if (m == WM_CLOSE) { DestroyWindow(h); return 0; }
  if (m == WM_DESTROY) { g.keys_wnd = nullptr; g.register_keys(true); g.draw(); return 0; }
  return DefWindowProcW(h, m, w, l);
}
void App::open_keys() {
  if (keys_wnd) { SetForegroundWindow(keys_wnd); return; }
  register_keys(false);  // 입력칸이 지금 쓰는 단축키도 받을 수 있게 잠시 푼다
  float s = GetDpiForSystem() / 96.f;
  auto px = [&](int v) { return (int)std::lround(v * s); };
  RECT r{0, 0, px(340), px(60 + K_COUNT * 36)};
  AdjustWindowRect(&r, WS_CAPTION | WS_SYSMENU, FALSE);
  int w = r.right - r.left, h = r.bottom - r.top;
  keys_wnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_CONTROLPARENT, L"ChecklistOverlayKeys", L"단축키 바꾸기", WS_CAPTION | WS_SYSMENU,
                             (GetSystemMetrics(SM_CXSCREEN) - w) / 2, (GetSystemMetrics(SM_CYSCREEN) - h) / 2, w, h, nullptr, nullptr, g_inst, nullptr);
  auto add = [&](const wchar_t* cls, const wchar_t* t, DWORD st, int x, int y, int cw, int ch, int id) {
    HWND c = CreateWindowExW(0, cls, t, WS_CHILD | WS_VISIBLE | st, px(x), px(y), px(cw), px(ch), keys_wnd, (HMENU)(INT_PTR)id, g_inst, nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)ui_font(s), 0);
    return c;
  };
  for (int i = 0; i < K_COUNT; i++) {
    add(L"STATIC", kKeys[i].label, 0, 16, 19 + i * 36, 130, 20, -1);
    HWND c = add(HOTKEY_CLASSW, L"", WS_TABSTOP | WS_BORDER, 150, 15 + i * 36, 174, 26, 100 + i);
    UINT m = cfg.keys[i].mod;
    BYTE f = (m & MOD_ALT ? HOTKEYF_ALT : 0) | (m & MOD_CONTROL ? HOTKEYF_CONTROL : 0) | (m & MOD_SHIFT ? HOTKEYF_SHIFT : 0);
    SendMessageW(c, HKM_SETHOTKEY, MAKEWORD(cfg.keys[i].vk, f), 0);
  }
  int by = 20 + K_COUNT * 36;
  add(L"BUTTON", L"저장", WS_TABSTOP | BS_DEFPUSHBUTTON, 150, by, 84, 28, IDOK);
  add(L"BUTTON", L"취소", WS_TABSTOP, 240, by, 84, 28, IDCANCEL);
  ShowWindow(keys_wnd, SW_SHOW);
  SetForegroundWindow(keys_wnd);
}

// ---- 창 메시지 ----
static LRESULT CALLBACK view_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
  switch (m) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;  // 눌러도 포커스를 가져오지 않는다
    case WM_NCHITTEST: return HTCLIENT;
    case WM_SETCURSOR: {
      POINT p;
      GetCursorPos(&p);
      ScreenToClient(h, &p);
      int i = g.hit_at(MAKELPARAM(p.x, p.y));
      SetCursor(LoadCursorW(nullptr, i < 0 ? IDC_ARROW : g.hits[i].act == A_DRAG ? IDC_SIZEALL : g.hits[i].act == A_NOTE ? IDC_IBEAM : IDC_HAND));
      return TRUE;
    }
    case WM_MOUSEMOVE: {
      if (g.drag == A_DRAG) { POINT p; GetCursorPos(&p); g.move_to(p, false); return 0; }
      if (g.drag == A_OPACITY) { g.slide(l); return 0; }
      int i = g.hit_at(l);
      if (i != g.hover) {
        g.hover = i;
        TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, h, 0};
        TrackMouseEvent(&t);
        g.draw();
      }
      return 0;
    }
    case WM_MOUSELEAVE: if (g.hover >= 0) { g.hover = -1; g.draw(); } return 0;
    case WM_LBUTTONDOWN: {
      if (g.note_wnd) g.close_note(true);  // 다른 곳을 누르면 쓰던 메모를 저장한다
      int i = g.hit_at(l);
      if (i < 0) return 0;
      Hit t = g.hits[i];
      if (t.act == A_DRAG || t.act == A_OPACITY) {
        g.drag = t.act;
        g.drag_off = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        SetCapture(h);
        if (t.act == A_OPACITY) g.slide(l);
      } else g.act(t);
      return 0;
    }
    case WM_LBUTTONUP:
      if (g.drag != A_NONE) {
        Act d = g.drag;
        g.drag = A_NONE;
        ReleaseCapture();
        if (d == A_DRAG) { POINT p; GetCursorPos(&p); g.move_to(p, true); } else g.cfg.save();
      }
      return 0;
    case WM_CAPTURECHANGED: g.drag = A_NONE; return 0;
    case WM_MOUSEWHEEL: g.scroll -= GET_WHEEL_DELTA_WPARAM(w) / 120.f * 60; g.draw(); return 0;
    case WM_DPICHANGED: g.set_scale(HIWORD(w)); if (g.drag != A_DRAG) g.draw(); return 0;
  }
  return DefWindowProcW(h, m, w, l);
}
static LRESULT CALLBACK host_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == g.taskbar_msg && m) { g.tray(true); return 0; }
  switch (m) {
    case WM_HOTKEY: g.on_hotkey((int)w - 1); return 0;
    case WM_APP_CHANGED: g.refresh(w == 0); return 0;
    case WM_APP_UPDATE: {
      std::unique_ptr<upd::Result> r((upd::Result*)l);
      g.on_update(std::move(*r));
      return 0;
    }
    case WM_APP_SHOW: g.show(true); g.set_ctl(true); return 0;
    case WM_APP_TRAY:
      if (l == WM_LBUTTONUP) { g.set_ctl(!g.ctl); g.return_focus(); }
      if (l == WM_RBUTTONUP) g.menu();
      return 0;
    case WM_TIMER:
      if (w == T_NOTICE) { KillTimer(h, T_NOTICE); g.notice.clear(); g.draw(); }
      if (w == T_UPDATE) { SetTimer(h, T_UPDATE, kCheckEvery, nullptr); if (g.cfg.auto_update) g.check_update(false); return 0; }
      if (w == T_TOPMOST) { g.remember_app(); g.try_install(); if (g.ready.kind == upd::Result::Ready) return 0; }
      if (w == T_TOPMOST && g.visible && !g.note_wnd) SetWindowPos(g.view, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
      return 0;
    case WM_DISPLAYCHANGE: case WM_SETTINGCHANGE: g.draw(); return 0;
    case WM_ENDSESSION: if (w) g.cfg.save(); return 0;
    case WM_CLOSE: DestroyWindow(h); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
  }
  return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR cmd, int) {
  g_inst = inst;
  if (wcsstr(cmd, L"mcp-stdio")) return run_stdio();  // --mcp-stdio도 받는다

  HANDLE once = CreateMutexW(nullptr, TRUE, L"Local\\ChecklistOverlay");
  bool exists = GetLastError() == ERROR_ALREADY_EXISTS, updated = wcsstr(cmd, L"--updated") != nullptr;
  // 업데이트로 다시 켜진 것이면 이전 버전이 꺼지기를 기다린다
  if (exists && updated) { DWORD w = WaitForSingleObject(once, 15000); exists = w != WAIT_OBJECT_0 && w != WAIT_ABANDONED; }
  if (exists) {  // 이미 떠 있으면 그 창을 조작 상태로 연다
    if (HWND w = FindWindowW(kHostClass, nullptr)) PostMessageW(w, WM_APP_SHOW, 0, 0);
    return 0;
  }
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  INITCOMMONCONTROLSEX ic{sizeof ic, ICC_HOTKEY_CLASS | ICC_STANDARD_CLASSES};
  InitCommonControlsEx(&ic);

  auto dir = data_dir();
  g.cfg.file = dir / L"config.json";
  if (!g.cfg.load()) {
    g.cfg.token = Config::new_token();
    if (g.cfg.token.empty() || !g.cfg.save()) {
      MessageBoxW(nullptr, (L"설정을 저장하지 못했습니다.\n" + g.cfg.file.wstring()).c_str(), L"체크리스트 오버레이", MB_OK | MB_ICONERROR);
      return 1;
    }
  }
  g.store = std::make_unique<cl::Store>(dir / L"data.json");

  D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &g.d2d);
  DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)&g.dw);
  if (!g.d2d || !g.dw) { MessageBoxW(nullptr, L"화면을 그릴 준비를 하지 못했습니다.", L"체크리스트 오버레이", MB_OK | MB_ICONERROR); return 1; }
  const std::pair<float, DWRITE_FONT_WEIGHT> f[5] = {{13, DWRITE_FONT_WEIGHT_NORMAL}, {14, DWRITE_FONT_WEIGHT_NORMAL}, {15, DWRITE_FONT_WEIGHT_NORMAL}, {18, DWRITE_FONT_WEIGHT_BOLD}, {13, DWRITE_FONT_WEIGHT_BOLD}};
  for (int i = 0; i < 5; i++) {
    if (FAILED(g.dw->CreateTextFormat(L"Malgun Gothic", nullptr, f[i].second, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, f[i].first, L"ko-kr", &g.fmt[i]))) return 1;
    g.dw->CreateEllipsisTrimmingSign(g.fmt[i], &g.dots[i]);
  }

  WNDCLASSW c{};
  c.hInstance = inst;
  c.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
  c.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  c.lpfnWndProc = host_proc; c.lpszClassName = kHostClass; RegisterClassW(&c);
  c.lpfnWndProc = view_proc; c.lpszClassName = kViewClass; RegisterClassW(&c);
  c.lpfnWndProc = note_proc; c.lpszClassName = L"ChecklistOverlayNote"; c.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH); RegisterClassW(&c);
  c.lpfnWndProc = keys_proc; c.lpszClassName = L"ChecklistOverlayKeys"; c.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1); RegisterClassW(&c);
  g.taskbar_msg = RegisterWindowMessageW(L"TaskbarCreated");
  g.host = CreateWindowExW(WS_EX_TOOLWINDOW, kHostClass, L"체크리스트 오버레이", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
  g.view = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kViewClass, L"체크리스트 오버레이",
                           WS_POPUP, g.cfg.placed ? g.cfg.x : 0, g.cfg.placed ? g.anchor().y : 0, 10, 10, nullptr, nullptr, inst, nullptr);
  if (!g.host || !g.view) return 1;
  g.set_scale(GetDpiForWindow(g.view));

  HWND host = g.host;
  DWORD ui = GetCurrentThreadId();  // 사람이 바꾼 것(1)과 에이전트가 바꾼 것(0)을 구분한다
  g.store->on_change = [host, ui] { PostMessageW(host, WM_APP_CHANGED, GetCurrentThreadId() == ui, 0); };
  g.server = std::make_unique<cl::Server>(*g.store, g.cfg.token);
  g.server_ok = g.server->start(g.cfg.port);
  g.register_keys(true);
  g.tray(true);
  if (auto w = g.store->load_warning(); !w.empty()) g.say(wide(w));
  for (auto& l : g.store->snapshot()) g.known.insert(l.id);
  g.cur = g.cfg.list;
  g.now = g.cfg.item;
  if (updated) g.say(wide(cl::kVersion) + L" 버전으로 업데이트했습니다");
  g.refresh(false);
  g.show(true);
  upd::clean_old(exe_path());
  SetTimer(g.host, T_UPDATE, kFirstCheck, nullptr);
  SetTimer(g.host, T_TOPMOST, 1000, nullptr);

  MSG m;
  while (GetMessageW(&m, nullptr, 0, 0) > 0) {
    if (g.keys_wnd && IsDialogMessageW(g.keys_wnd, &m)) continue;
    TranslateMessage(&m);
    DispatchMessageW(&m);
  }
  g.tray(false);
  g.register_keys(false);
  g.server->stop();
  g.remember_place();
  g.cfg.save();
  CloseHandle(once);
  return 0;
}
