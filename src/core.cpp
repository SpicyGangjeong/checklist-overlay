#include "core.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>
#include <thread>
#include "../third_party/httplib.h"

namespace cl {
namespace {
constexpr size_t kMaxItems = 500, kMaxLists = 200, kMaxText = 2000;

std::string trim(const std::string& s) {
  auto a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
  return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}
std::string str(const json& o, const char* key, bool required = false) {
  std::string v;
  if (o.contains(key) && !o[key].is_null()) {
    if (!o[key].is_string()) throw ApiError(400, std::string(key) + " must be a string");
    v = trim(o[key].get<std::string>());
  }
  if (required && v.empty()) throw ApiError(400, std::string(key) + " is required");
  if (v.size() > kMaxText) throw ApiError(400, std::string(key) + " is too long (max 2000 bytes)");
  return v;
}
bool flag(const json& o, const char* key, bool def) {
  if (!o.contains(key) || o[key].is_null()) return def;
  if (!o[key].is_boolean()) throw ApiError(400, std::string(key) + " must be true or false");
  return o[key].get<bool>();
}
Item item_from(const json& j) {
  Item it;
  if (j.is_string()) it.title = trim(j.get<std::string>());
  else if (j.is_object()) {
    it.title = str(j, "title", true);
    it.expect = str(j, "expect");
    it.group = str(j, "group");
    it.ref = str(j, "ref");
  } else throw ApiError(400, "each item must be an object with a title");
  if (it.title.empty()) throw ApiError(400, "title is required");
  if (it.title.size() > kMaxText) throw ApiError(400, "title is too long (max 2000 bytes)");
  return it;
}
std::vector<Item> items_from(const json& args) {
  if (!args.contains("items") || !args["items"].is_array() || args["items"].empty())
    throw ApiError(400, "items must be a non-empty array");
  std::vector<Item> v;
  for (auto& j : args["items"]) v.push_back(item_from(j));
  return v;
}
void append(List& l, std::vector<Item> v) {
  if (l.items.size() + v.size() > kMaxItems) throw ApiError(400, "a list can hold at most 500 items");
  for (auto& it : v) { it.id = l.next_item++; l.items.push_back(std::move(it)); }
}
void put(json& j, const char* k, const std::string& v) { if (!v.empty()) j[k] = v; }
json item_json(const Item& i) {
  json j{{"id", i.id}};
  put(j, "group", i.group);
  j["title"] = i.title;
  put(j, "expect", i.expect);
  put(j, "ref", i.ref);
  j["status"] = i.status;
  put(j, "note", i.note);
  put(j, "checked_at", i.checked_at);
  put(j, "recheck_reason", i.recheck_reason);
  return j;
}
json summary(const List& l) {
  json j{{"list_id", l.id}, {"title", l.title}};
  put(j, "project", l.project);
  put(j, "source", l.source);
  put(j, "ref", l.ref);
  j["created_at"] = l.created_at;
  j["archived"] = l.archived;
  j["finished"] = l.finished();
  j["counts"] = {{"total", l.items.size()}, {"pending", l.count("pending")}, {"ok", l.count("ok")},
                 {"problem", l.count("problem")}, {"skipped", l.count("skipped")}};
  return j;
}
bool valid_status(const std::string& s) { return s == "pending" || s == "ok" || s == "problem" || s == "skipped"; }
}  // namespace

std::string dump(const json& j, int indent) { return j.dump(indent, ' ', false, json::error_handler_t::replace); }

const Item* List::first_pending() const {
  for (auto& i : items) if (!i.done()) return &i;
  return nullptr;
}
int List::count(const std::string& s) const {
  return (int)std::count_if(items.begin(), items.end(), [&](const Item& i) { return i.status == s; });
}

std::string now_iso() {
  int Y, M, D, h, m, s, off;
#ifdef _WIN32
  // C 런타임은 에이전트에게서 물려받은 TZ 환경 변수를 따르므로 Windows 설정을 직접 읽는다
  SYSTEMTIME u, l;
  FILETIME fu, fl;
  GetSystemTime(&u);
  if (!SystemTimeToTzSpecificLocalTime(nullptr, &u, &l)) l = u;
  SystemTimeToFileTime(&u, &fu);
  SystemTimeToFileTime(&l, &fl);
  auto v = [](FILETIME f) { return (long long)(((unsigned long long)f.dwHighDateTime << 32) | f.dwLowDateTime); };
  off = (int)((v(fl) - v(fu)) / 600000000LL);
  Y = l.wYear; M = l.wMonth; D = l.wDay; h = l.wHour; m = l.wMinute; s = l.wSecond;
#else
  std::time_t t = std::time(nullptr);
  std::tm lo{};
  localtime_r(&t, &lo);
  off = (int)(lo.tm_gmtoff / 60);
  Y = lo.tm_year + 1900; M = lo.tm_mon + 1; D = lo.tm_mday; h = lo.tm_hour; m = lo.tm_min; s = lo.tm_sec;
#endif
  int a = std::abs(off);
  char b[96];
  std::snprintf(b, sizeof b, "%04d-%02d-%02dT%02d:%02d:%02d%c%02d:%02d", Y, M, D, h, m, s, off < 0 ? '-' : '+', a / 60, a % 60);
  return b;
}

bool write_atomic(const std::filesystem::path& file, const std::string& data) {
  auto tmp = file; tmp += ".tmp";
  std::error_code ec;
  {
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    f << data;
    f.close();
    if (!f) { std::filesystem::remove(tmp, ec); return false; }
  }
  // 백신이나 동기화 프로그램이 잠깐 잡고 있을 수 있어 몇 번 다시 시도한다
  for (int i = 0; i < 5; i++) {
    std::filesystem::rename(tmp, file, ec);
    if (!ec) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  std::filesystem::remove(tmp, ec);
  return false;
}

Store::Store(std::filesystem::path file) : file_(std::move(file)) {
  std::error_code ec;
  if (!std::filesystem::exists(file_, ec)) return;
  try {
    std::ifstream f(file_, std::ios::binary);
    json j = json::parse(f);
    next_list_ = j.value("next_list", 1);
    rev_ = j.value("rev", 0LL);
    for (auto& o : j.at("lists")) {
      List l;
      l.id = o.at("id"); l.title = o.at("title");
      l.project = o.value("project", ""); l.source = o.value("source", ""); l.ref = o.value("ref", "");
      l.created_at = o.value("created_at", ""); l.archived = o.value("archived", false);
      l.next_item = o.value("next_item", 1); l.rev = o.value("rev", 0LL);
      for (auto& i : o.at("items")) {
        Item it;
        it.id = i.at("id"); it.title = i.at("title");
        it.group = i.value("group", ""); it.expect = i.value("expect", ""); it.ref = i.value("ref", "");
        it.note = i.value("note", ""); it.status = i.value("status", "pending");
        it.checked_at = i.value("checked_at", ""); it.recheck_reason = i.value("recheck_reason", "");
        if (!valid_status(it.status)) it.status = "pending";
        l.items.push_back(std::move(it));
      }
      lists_.push_back(std::move(l));
    }
  } catch (const std::exception&) {
    // 읽지 못한 파일은 덮어쓰지 않고 옆에 남겨 둔다
    lists_.clear(); next_list_ = 1; rev_ = 0;
    auto bad = file_; bad += ".broken-" + std::to_string(std::time(nullptr));
    std::filesystem::rename(file_, bad, ec);
    load_warning_ = "저장 파일을 읽지 못해 새로 시작했습니다";
  }
}

std::vector<List> Store::snapshot() const { std::lock_guard g(m_); return lists_; }
std::string Store::save_error() const { std::lock_guard g(m_); return save_error_; }

List& Store::need(const json& args) {
  auto id = str(args, "list_id", true);
  for (auto& l : lists_) if (l.id == id) return l;
  throw ApiError(404, "no list with id " + id);
}

// m_를 잡은 채로 부른다
void Store::commit(List* t) {
  if (t) t->rev = ++rev_;
  json j{{"next_list", next_list_}, {"rev", rev_}, {"lists", json::array()}};
  for (auto& l : lists_) {
    json o{{"id", l.id}, {"title", l.title}, {"project", l.project}, {"source", l.source}, {"ref", l.ref},
           {"created_at", l.created_at}, {"archived", l.archived}, {"next_item", l.next_item}, {"rev", l.rev},
           {"items", json::array()}};
    for (auto& i : l.items) o["items"].push_back(item_json(i));
    j["lists"].push_back(std::move(o));
  }
  save_error_ = write_atomic(file_, dump(j, 1)) ? "" : "저장하지 못했습니다. 디스크 공간과 권한을 확인해 주세요";
  if (on_change) on_change();
}

std::string Store::add_list(List l) {
  std::lock_guard g(m_);
  if (lists_.size() >= kMaxLists) {  // 가득 차면 가장 오래된 보관 목록부터 비운다
    auto it = std::find_if(lists_.begin(), lists_.end(), [](const List& x) { return x.archived; });
    if (it == lists_.end()) throw ApiError(400, "too many lists; archive some first");
    lists_.erase(it);
  }
  l.id = "list-" + std::to_string(next_list_++);
  l.created_at = now_iso();
  auto items = std::move(l.items);
  l.items.clear();
  append(l, std::move(items));
  lists_.push_back(std::move(l));
  commit(&lists_.back());
  return lists_.back().id;
}

json Store::create(const json& a) {
  List l;
  l.title = str(a, "title", true);
  l.project = str(a, "project");
  l.source = str(a, "source");
  l.ref = str(a, "ref");
  l.items = items_from(a);
  if (l.items.size() > kMaxItems) throw ApiError(400, "a list can hold at most 500 items");
  auto id = add_list(std::move(l));
  return results({{"list_id", id}});
}

json Store::add_items(const json& a) {
  {
    std::lock_guard g(m_);
    List& l = need(a);
    append(l, items_from(a));
    l.archived = false;
    commit(&l);
  }
  return results({{"list_id", a["list_id"]}});
}

json Store::update_item(const json& a) {
  std::lock_guard g(m_);
  List& l = need(a);
  if (!a.contains("item_id") || !a["item_id"].is_number_integer()) throw ApiError(400, "item_id must be an integer");
  int id = a["item_id"].get<int>();
  auto it = std::find_if(l.items.begin(), l.items.end(), [&](const Item& i) { return i.id == id; });
  if (it == l.items.end()) throw ApiError(404, "no item " + std::to_string(id) + " in " + l.id);
  Item n = *it;
  if (a.contains("title")) n.title = str(a, "title", true);
  if (a.contains("expect")) n.expect = str(a, "expect");
  if (a.contains("group")) n.group = str(a, "group");
  if (a.contains("ref")) n.ref = str(a, "ref");
  // 확인할 내용이 바뀌면 예전 확인은 더 이상 맞지 않으므로 다시 보게 한다
  if (flag(a, "recheck", false) || n.title != it->title || n.expect != it->expect) {
    n.status = "pending";
    n.checked_at.clear();
    n.note.clear();
    n.recheck_reason = str(a, "reason");
    l.archived = false;
  }
  *it = n;
  commit(&l);
  return {{"list_id", l.id}, {"item", item_json(n)}};
}

json Store::results(const json& a) const {
  std::lock_guard g(m_);
  const List& l = need(a);
  auto only = str(a, "status");
  if (!only.empty() && !valid_status(only)) throw ApiError(400, "status must be pending, ok, problem or skipped");
  json j = summary(l);
  j["items"] = json::array();
  for (auto& i : l.items) if (only.empty() || i.status == only) j["items"].push_back(item_json(i));
  return j;
}

json Store::lists(const json& a) const {
  std::lock_guard g(m_);
  bool all = flag(a, "include_archived", false);
  auto project = str(a, "project");
  json j{{"lists", json::array()}};
  for (auto& l : lists_)
    if ((all || !l.archived) && (project.empty() || l.project == project)) j["lists"].push_back(summary(l));
  return j;
}

json Store::archive(const json& a) {
  std::lock_guard g(m_);
  List& l = need(a);
  l.archived = flag(a, "archived", true);
  commit(&l);
  return summary(l);
}

bool Store::mark(const std::string& list, int item, const std::string& status, std::string at) {
  std::lock_guard g(m_);
  for (auto& l : lists_) if (l.id == list)
    for (auto& i : l.items) if (i.id == item) {
      i.status = status;
      i.checked_at = status == "pending" ? "" : at.empty() ? now_iso() : at;
      commit(&l);
      return true;
    }
  return false;
}

bool Store::set_note(const std::string& list, int item, const std::string& note) {
  std::lock_guard g(m_);
  for (auto& l : lists_) if (l.id == list)
    for (auto& i : l.items) if (i.id == item) {
      auto n = trim(note);
      if (n != i.note) { i.note = n; commit(&l); }
      return true;
    }
  return false;
}

// "- [ ] 할 일: 정상 기준" 목록을 읽는다. 채팅에서 인용(>)으로 복사한 것과 번호 제목도 받는다.
std::vector<Item> parse_markdown(const std::string& text) {
  std::vector<Item> v;
  std::string group, line;
  std::istringstream in(text);
  while (std::getline(in, line)) {
    line = trim(line);
    while (!line.empty() && line[0] == '>') line = trim(line.substr(1));
    if (line.empty()) continue;
    std::string s = line;
    if (s.size() > 1 && (s[0] == '-' || s[0] == '*') && s[1] == ' ') s = trim(s.substr(2));
    bool box = s.size() >= 3 && s[0] == '[' && (s.compare(0, 2, "[]") == 0 || (s[2] == ']' && strchr(" xX", s[1])));
    std::string plain;
    if (box) {
      bool checked = s[1] == 'x' || s[1] == 'X';
      for (char c : s.substr(s[1] == ']' ? 2 : 3)) if (c != '`') plain += c;
      size_t p;
      while ((p = plain.find("**")) != std::string::npos) plain.erase(p, 2);
      plain = trim(plain);
      if (plain.empty() || v.size() >= kMaxItems) continue;
      Item it;
      it.group = group;
      p = plain.find(": ");
      it.title = trim(plain.substr(0, p));
      if (p != std::string::npos) it.expect = trim(plain.substr(p + 2));
      if (checked) it.status = "ok";
      v.push_back(std::move(it));
    } else if (s == line && line.size() <= 120) {  // 글머리표가 아닌 짧은 줄은 묶음 제목으로 본다
      for (char c : line) if (c != '#' && c != '*' && c != '`') plain += c;
      plain = trim(plain);
      size_t d = 0;
      while (d < plain.size() && isdigit((unsigned char)plain[d])) d++;
      if (d && d + 1 < plain.size() && plain[d] == '.' && plain[d + 1] == ' ') plain = trim(plain.substr(d + 2));
      group = plain;
    }
  }
  return v;
}

std::string to_markdown(const List& l) {
  std::string out = "## " + l.title + "\n", group;
  for (auto& i : l.items) {
    if (i.group != group) { group = i.group; if (!group.empty()) out += "\n**" + group + "**\n"; }
    const char* n = i.status == "ok" ? "정상" : i.status == "problem" ? "문제" : i.status == "skipped" ? "건너뜀" : "미확인";
    out += std::string("- [") + (i.status == "ok" ? "x" : " ") + "] " + i.title + ": " + n;
    if (!i.note.empty()) out += ", 메모: " + i.note;
    if (i.checked_at.size() >= 16) out += " (" + i.checked_at.substr(0, 10) + " " + i.checked_at.substr(11, 5) + ")";
    out += "\n";
  }
  return out;
}

// ---- MCP ----
namespace {
const char* kModern = "2026-07-28";
const std::vector<std::string> kLegacy{"2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05"};
const char* kMetaVersion = "io.modelcontextprotocol/protocolVersion";
const char* kInstructions =
    "Shows checklists in a small overlay that floats on the user's screen, for things only a person can verify "
    "(how a screen looks, how a game plays, a document's layout). Instead of printing a manual checklist in chat, "
    "call checklist_create. Keep title a short action or place to look and expect what the user should see when it "
    "is right, both in the user's language. You cannot mark items yourself. After the user says they are done, call "
    "checklist_get_results, then fix items whose status is problem, reading note. If later changes make an earlier "
    "check stale, call checklist_update_item with recheck=true and a short reason.";

json prop(const char* type, const char* desc) { return {{"type", type}, {"description", desc}}; }
json schema(json props, std::vector<std::string> req) {
  json s{{"type", "object"}, {"properties", std::move(props)}};
  if (!req.empty()) s["required"] = req;
  return s;
}
json tools() {
  json item = schema({{"title", prop("string", "Short action or place to look")},
                      {"expect", prop("string", "What the user sees when it is right")},
                      {"group", prop("string", "Heading shared by neighbouring items, such as a PR or screen")},
                      {"ref", prop("string", "Commit, PR or URL this item checks")}}, {"title"});
  json items{{"type", "array"}, {"items", item}, {"minItems", 1}, {"maxItems", 500}};
  json list_id = prop("string", "Id returned by checklist_create or checklist_list, such as list-3");
  auto tool = [](const char* n, const char* title, const char* d, json s, bool ro, bool idem) {
    return json{{"name", n}, {"title", title}, {"description", d}, {"inputSchema", std::move(s)},
                {"annotations", {{"readOnlyHint", ro}, {"destructiveHint", false}, {"idempotentHint", idem}, {"openWorldHint", false}}}};
  };
  return json::array({
      tool("checklist_create", "Create checklist",
           "Show a new checklist in the user's screen overlay. Returns its list_id and items with ids.",
           schema({{"title", prop("string", "Name of the checklist")}, {"items", items},
                   {"project", prop("string", "Project name, to tell lists of different projects apart")},
                   {"source", prop("string", "Your agent name, such as Codex or Claude Code")},
                   {"ref", prop("string", "Commit or branch being checked")}}, {"title", "items"}), false, false),
      tool("checklist_add_items", "Add items", "Append items to an existing checklist.",
           schema({{"list_id", list_id}, {"items", items}}, {"list_id", "items"}), false, false),
      tool("checklist_get_results", "Get results",
           "Read what the user marked: status is pending, ok, problem or skipped, with their note and the time checked.",
           schema({{"list_id", list_id}, {"status", {{"type", "string"}, {"enum", {"pending", "ok", "problem", "skipped"}},
                   {"description", "Return only items with this status"}}}}, {"list_id"}), true, true),
      tool("checklist_list", "List checklists", "List checklists with their progress.",
           schema({{"project", prop("string", "Only lists of this project")},
                   {"include_archived", prop("boolean", "Also return archived lists")}}, {}), true, true),
      tool("checklist_update_item", "Update item",
           "Change an item or ask the user to check it again. Changing title or expect also resets it to pending.",
           schema({{"list_id", list_id}, {"item_id", prop("integer", "Item id")}, {"title", prop("string", "New title")},
                   {"expect", prop("string", "New expected result")}, {"group", prop("string", "New group")},
                   {"ref", prop("string", "New ref")}, {"recheck", prop("boolean", "Reset to pending")},
                   {"reason", prop("string", "Why it must be checked again, shown to the user")}}, {"list_id", "item_id"}), false, true),
      tool("checklist_archive", "Archive checklist", "Hide a finished checklist from the overlay, or bring it back with archived=false.",
           schema({{"list_id", list_id}, {"archived", prop("boolean", "Default true")}}, {"list_id"}), false, true),
  });
}
bool call_tool(Store& s, const std::string& n, const json& a, json& out) {
  if (n == "checklist_create") out = s.create(a);
  else if (n == "checklist_add_items") out = s.add_items(a);
  else if (n == "checklist_get_results") out = s.results(a);
  else if (n == "checklist_list") out = s.lists(a);
  else if (n == "checklist_update_item") out = s.update_item(a);
  else if (n == "checklist_archive") out = s.archive(a);
  else return false;
  return true;
}
json supported() { json v = json::array({kModern}); for (auto& x : kLegacy) v.push_back(x); return v; }
Reply fail(int http, const json& id, int code, const std::string& msg, json data = nullptr) {
  json e{{"code", code}, {"message", msg}};
  if (!data.is_null()) e["data"] = data;
  return {http, dump({{"jsonrpc", "2.0"}, {"id", id}, {"error", e}})};
}
std::string decode_name(const std::string& v) {  // =?base64?...?=
  const std::string pre = "=?base64?";
  if (v.size() < pre.size() + 2 || v.compare(0, pre.size(), pre) || v.compare(v.size() - 2, 2, "?=")) return v;
  std::string out;
  int val = 0, bits = 0;
  for (char c : v.substr(pre.size(), v.size() - pre.size() - 2)) {
    static const std::string t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    auto p = t.find(c);
    if (p == std::string::npos) break;
    val = ((val << 6) | (int)p) & 0xffffff; bits += 6;
    if (bits >= 8) { bits -= 8; out += char((val >> bits) & 255); }
  }
  return out;
}
}  // namespace

Reply handle_mcp(Store& store, const std::string& body, const Header* h) {
  json m = json::parse(body, nullptr, false);
  if (m.is_discarded()) return fail(400, nullptr, -32700, "Parse error");
  if (!m.is_object() || !m.contains("method") || !m["method"].is_string()) return fail(400, nullptr, -32600, "Invalid Request");
  std::string method = m["method"];
  if (!m.contains("id")) return {202, ""};  // 알림에는 답하지 않는다
  json id = m["id"];
  if (!id.is_string() && !id.is_number()) return fail(400, nullptr, -32600, "Invalid Request");
  json params = m.contains("params") ? m["params"] : json::object();
  if (!params.is_object()) return fail(h ? 400 : 200, id, -32602, "params must be an object");

  // 2026-07-28부터는 요청마다 _meta에 버전이 온다. 없으면 initialize를 쓰는 예전 방식이다.
  std::string ver;
  if (params.contains("_meta") && params["_meta"].is_object() && params["_meta"].contains(kMetaVersion) &&
      params["_meta"][kMetaVersion].is_string())
    ver = params["_meta"][kMetaVersion];
  bool modern = !ver.empty();
  std::string hv = h ? (*h)("MCP-Protocol-Version") : "";
  if (h && (modern || hv == kModern)) {
    if (hv != ver) return fail(400, id, -32020, "Header mismatch: MCP-Protocol-Version does not match _meta");
    if ((*h)("Mcp-Method") != method) return fail(400, id, -32020, "Header mismatch: Mcp-Method does not match method");
    if (method == "tools/call" && (!params.contains("name") || params["name"] != decode_name((*h)("Mcp-Name"))))
      return fail(400, id, -32020, "Header mismatch: Mcp-Name does not match params.name");
  }
  auto known = [](const std::string& v) { return v == kModern || std::count(kLegacy.begin(), kLegacy.end(), v); };
  if (modern && ver != kModern)
    return fail(h ? 400 : 200, id, -32022, "Unsupported protocol version", {{"supported", supported()}, {"requested", ver}});
  if (!modern && !hv.empty() && !known(hv))
    return fail(400, id, -32022, "Unsupported protocol version", {{"supported", supported()}, {"requested", hv}});

  json info{{"name", kName}, {"version", kVersion}}, r;
  if (method == "initialize" && !modern) {
    std::string want = params.contains("protocolVersion") && params["protocolVersion"].is_string() ? params["protocolVersion"].get<std::string>() : "";
    if (!std::count(kLegacy.begin(), kLegacy.end(), want)) want = kLegacy[0];
    r = {{"protocolVersion", want}, {"capabilities", {{"tools", json::object()}}}, {"serverInfo", info}, {"instructions", kInstructions}};
  } else if (method == "ping" && !modern) {
    r = json::object();
  } else if (method == "server/discover") {
    r = {{"supportedVersions", supported()}, {"capabilities", {{"tools", json::object()}}}, {"instructions", kInstructions},
         {"ttlMs", 3600000}, {"cacheScope", "private"}};
    modern = true;
  } else if (method == "tools/list") {
    r = {{"tools", tools()}};
    if (modern) { r["ttlMs"] = 3600000; r["cacheScope"] = "private"; }
  } else if (method == "tools/call") {
    if (!params.contains("name") || !params["name"].is_string()) return fail(h ? 400 : 200, id, -32602, "name is required");
    json args = params.contains("arguments") && !params["arguments"].is_null() ? params["arguments"] : json::object(), out;
    try {
      if (!args.is_object()) throw ApiError(400, "arguments must be an object");
      if (!call_tool(store, params["name"], args, out))
        return fail(200, id, -32602, "Unknown tool: " + params["name"].get<std::string>());
      r = {{"content", json::array({{{"type", "text"}, {"text", dump(out)}}})}, {"structuredContent", out}, {"isError", false}};
    } catch (const ApiError& e) {
      r = {{"content", json::array({{{"type", "text"}, {"text", e.what()}}})}, {"isError", true}};
    }
  } else {
    return fail(h && modern ? 404 : 200, id, -32601, "Method not found: " + method);
  }
  if (modern) { r["resultType"] = "complete"; r["_meta"] = {{"io.modelcontextprotocol/serverInfo", info}}; }
  return {200, dump({{"jsonrpc", "2.0"}, {"id", id}, {"result", r}})};
}

// ---- HTTP ----
struct Server::Impl {
  Store& store;
  std::string token;
  httplib::Server http;
  std::thread th;
  int port = 0;
  Impl(Store& s, std::string t) : store(s), token(std::move(t)) {}

  bool authorized(const httplib::Request& q) const {
    std::string got = q.get_header_value("Authorization"), want = "Bearer " + token;
    if (got.size() != want.size()) return false;
    unsigned char d = 0;
    for (size_t i = 0; i < got.size(); i++) d |= got[i] ^ want[i];
    return !d;
  }
  bool local(std::string host) const {
    for (auto n : {"127.0.0.1", "localhost"})
      if (host == std::string(n) + ":" + std::to_string(port)) return true;
    return false;
  }
};

Server::Server(Store& s, std::string t) : p_(std::make_unique<Impl>(s, std::move(t))) {
  auto& http = p_->http;
  Impl* I = p_.get();
  http.new_task_queue = [] { return new httplib::ThreadPool(8); };
  http.set_payload_max_length(1024 * 1024);
  http.set_read_timeout(10); http.set_write_timeout(10); http.set_keep_alive_timeout(5);
  http.set_idle_interval(1);  // Windows 기본값은 1ms마다 깨어나 CPU를 쓴다. 새 연결은 이 값과 상관없이 바로 받는다
  auto err = [](httplib::Response& r, int code, const std::string& m) {
    r.status = code;
    r.set_content(dump({{"error", m}}), "application/json");
  };
  http.set_pre_routing_handler([I, err](const httplib::Request& q, httplib::Response& r) {
    // 웹페이지가 몰래 보내는 요청(DNS rebinding 포함)을 막는다
    auto origin = q.get_header_value("Origin");
    if (!I->local(q.get_header_value("Host")) ||
        (q.has_header("Origin") && !(origin.rfind("http://", 0) == 0 && I->local(origin.substr(7))))) {
      err(r, 403, "requests from other sites are not allowed");
      return httplib::Server::HandlerResponse::Handled;
    }
    if (q.path != "/health" && !I->authorized(q)) {
      r.set_header("WWW-Authenticate", "Bearer");
      err(r, 401, "missing or wrong token");
      return httplib::Server::HandlerResponse::Handled;
    }
    return httplib::Server::HandlerResponse::Unhandled;
  });
  http.set_exception_handler([err](const httplib::Request&, httplib::Response& r, std::exception_ptr ep) {
    try { std::rethrow_exception(ep); }
    catch (const ApiError& e) { err(r, e.http, e.what()); }
    catch (const std::exception& e) { err(r, 500, e.what()); }
  });
  http.Get("/health", [](const httplib::Request&, httplib::Response& r) {
    r.set_content(dump({{"app", kName}, {"version", kVersion}}), "application/json");
  });
  auto send = [](httplib::Response& r, const Reply& y) {
    r.status = y.http;
    if (!y.body.empty()) r.set_content(y.body, "application/json");
  };
  http.Post("/mcp", [I, send](const httplib::Request& q, httplib::Response& r) {
    Header h = [&](const char* n) { return q.get_header_value(n); };
    send(r, handle_mcp(I->store, q.body, &h));
  });
  http.Post("/mcp-stdio", [I, send](const httplib::Request& q, httplib::Response& r) { send(r, handle_mcp(I->store, q.body, nullptr)); });
  auto no = [err](const httplib::Request&, httplib::Response& r) { r.set_header("Allow", "POST"); err(r, 405, "use POST"); };
  http.Get("/mcp", no);
  http.Delete("/mcp", no);

  // REST: 도구와 같은 동작을 주소로 연다
  auto body = [](const httplib::Request& q) {
    if (q.body.empty()) return json(json::object());
    json j = json::parse(q.body, nullptr, false);
    if (!j.is_object()) throw ApiError(400, "body must be a JSON object");
    return j;
  };
  auto ok = [](httplib::Response& r, const json& j, int code = 200) { r.status = code; r.set_content(dump(j), "application/json"); };
  http.Get("/api/lists", [=](const httplib::Request& q, httplib::Response& r) {
    json a{{"include_archived", q.get_param_value("include_archived") == "true"}};
    if (q.has_param("project")) a["project"] = q.get_param_value("project");
    ok(r, I->store.lists(a));
  });
  http.Post("/api/lists", [=](const httplib::Request& q, httplib::Response& r) { ok(r, I->store.create(body(q)), 201); });
  http.Get(R"(/api/lists/([\w-]+))", [=](const httplib::Request& q, httplib::Response& r) {
    json a{{"list_id", q.matches[1].str()}};
    if (q.has_param("status")) a["status"] = q.get_param_value("status");
    ok(r, I->store.results(a));
  });
  http.Post(R"(/api/lists/([\w-]+)/items)", [=](const httplib::Request& q, httplib::Response& r) {
    json a = body(q); a["list_id"] = q.matches[1].str(); ok(r, I->store.add_items(a), 201);
  });
  http.Patch(R"(/api/lists/([\w-]+)/items/(\d{1,9}))", [=](const httplib::Request& q, httplib::Response& r) {
    json a = body(q); a["list_id"] = q.matches[1].str(); a["item_id"] = std::stoi(q.matches[2].str()); ok(r, I->store.update_item(a));
  });
  http.Post(R"(/api/lists/([\w-]+)/archive)", [=](const httplib::Request& q, httplib::Response& r) {
    json a = body(q); a["list_id"] = q.matches[1].str(); ok(r, I->store.archive(a));
  });
}
Server::~Server() { stop(); }
bool Server::start(int port) {
  p_->port = port;
  if (!p_->http.bind_to_port("127.0.0.1", port)) return false;
  p_->th = std::thread([this] { p_->http.listen_after_bind(); });
  p_->http.wait_until_ready();
  return true;
}
void Server::stop() {
  p_->http.stop();
  if (p_->th.joinable()) p_->th.join();
}

bool ping(int port) {
  httplib::Client c("127.0.0.1", port);
  c.set_connection_timeout(1); c.set_read_timeout(2);
  auto r = c.Get("/health");
  if (!r || r->status != 200) return false;
  json j = json::parse(r->body, nullptr, false);
  return j.is_object() && j.value("app", "") == kName;
}
bool post_stdio(int port, const std::string& token, const std::string& line, Reply& out) {
  httplib::Client c("127.0.0.1", port);
  c.set_connection_timeout(2); c.set_read_timeout(15);
  auto r = c.Post("/mcp-stdio", {{"Authorization", "Bearer " + token}}, line, "application/json");
  if (!r) return false;
  out = {r->status, r->body};
  return true;
}
}  // namespace cl
