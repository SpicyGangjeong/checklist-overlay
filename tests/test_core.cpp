// 핵심부 시험. 인자를 주면(포트 토큰 폴더) 화면 없는 서버로 돌아 실제 클라이언트로 시험할 수 있다.
#include <cstdio>
#include <iostream>
#include <thread>
#include <fstream>
#include "../src/core.hpp"
using namespace cl;
static int bad = 0;
#define CHECK(x) do { if (!(x)) { bad++; std::printf("FAIL %d: %s\n", __LINE__, #x); } } while (0)
template <class F> static int code(F f) { try { f(); } catch (const ApiError& e) { return e.http; } return 0; }

int main(int argc, char** argv) {
  if (argc == 4) {
    std::filesystem::create_directories(argv[3]);
    Store s(std::filesystem::path(argv[3]) / "data.json");
    Server v(s, argv[2]);
    if (!v.start(std::stoi(argv[1]))) { std::puts("port busy"); return 1; }
    std::puts("ready"); std::fflush(stdout);
    std::string l;
    while (std::getline(std::cin, l)) {  // "mark list-1 2 ok"로 사람의 표시를 흉내 낸다
      char id[64], st[32]; int n;
      if (std::sscanf(l.c_str(), "mark %63s %d %31s", id, &n, st) == 3) { s.mark(id, n, st); std::puts("marked"); std::fflush(stdout); }
    }
    return 0;
  }
  auto dir = std::filesystem::temp_directory_path() / ("cl-test-" + std::to_string(std::time(nullptr)));
  std::filesystem::create_directories(dir);
  auto file = dir / "data.json";
  {
    Store s(file);
    int changes = 0;
    s.on_change = [&] { changes++; };
    auto r = s.create({{"title", "화면 확인"}, {"project", "A"}, {"items", {{{"title", "가"}, {"expect", "나"}}, "다"}}});
    CHECK(r["list_id"] == "list-1"); CHECK(r["counts"]["pending"] == 2); CHECK(r["finished"] == false); CHECK(changes == 1);
    CHECK(s.mark("list-1", 1, "ok")); CHECK(s.mark("list-1", 2, "problem")); CHECK(s.set_note("list-1", 2, " 가려짐 "));
    CHECK(!s.mark("list-1", 9, "ok")); CHECK(!s.mark("x", 1, "ok"));
    r = s.results({{"list_id", "list-1"}, {"status", "problem"}});
    CHECK(r["finished"] == true); CHECK(r["items"].size() == 1); CHECK(r["items"][0]["note"] == "가려짐"); CHECK(r["items"][0]["checked_at"].get<std::string>().size() == 25);
    s.update_item({{"list_id", "list-1"}, {"item_id", 1}, {"group", "묶음"}});
    CHECK(s.snapshot()[0].items[0].status == "ok");  // 묶음만 바꾸면 확인은 남는다
    r = s.update_item({{"list_id", "list-1"}, {"item_id", 1}, {"expect", "새 기준"}, {"reason", "병합"}});
    CHECK(r["item"]["status"] == "pending"); CHECK(r["item"]["recheck_reason"] == "병합");
    CHECK(code([&] { s.create({{"title", "x"}}); }) == 400);
    CHECK(code([&] { s.create({{"title", 3}, {"items", {"a"}}}); }) == 400);
    CHECK(code([&] { s.create({{"title", "x"}, {"items", {{{"expect", "a"}}}}}); }) == 400);
    CHECK(code([&] { s.results({{"list_id", "없음"}}); }) == 404);
    CHECK(code([&] { s.update_item({{"list_id", "list-1"}, {"item_id", 99}}); }) == 404);
    json many = json::array(); for (int i = 0; i < 501; i++) many.push_back("a");
    CHECK(code([&] { s.create({{"title", "x"}, {"items", many}}); }) == 400);
    CHECK(s.snapshot().size() == 1);
    s.archive({{"list_id", "list-1"}});
    CHECK(s.lists(json::object())["lists"].empty()); CHECK(s.lists({{"include_archived", true}})["lists"].size() == 1);
    s.add_items({{"list_id", "list-1"}, {"items", {"라"}}});
    CHECK(s.lists({{"project", "A"}})["lists"].size() == 1);  // 항목이 더해지면 보관에서 나온다
    // 여러 에이전트가 동시에 써도 빠지거나 겹치지 않는다
    std::vector<std::thread> t;
    for (int k = 0; k < 8; k++) t.emplace_back([&] { for (int i = 0; i < 10; i++) s.add_items({{"list_id", "list-1"}, {"items", {"동시"}}}); });
    for (auto& x : t) x.join();
    auto l = s.snapshot()[0]; CHECK(l.items.size() == 83); CHECK(l.items.back().id == 83);
  }
  { Store s(file); auto v = s.snapshot(); CHECK(v.size() == 1 && v[0].items.size() == 83); CHECK(v[0].items[1].note == "가려짐"); }
  { std::ofstream(file) << "{깨짐"; Store s(file); CHECK(s.snapshot().empty()); CHECK(!s.load_warning().empty());
    int kept = 0; for (auto& e : std::filesystem::directory_iterator(dir)) kept += e.path().string().find("broken") != std::string::npos; CHECK(kept == 1); }

  auto v = parse_markdown("> **1. 합친 뒤 (505)**\r\n> [ ] 일섬: `Miss`가 뜸: 확인\r\n\n2. 504 화면\n\n- [ ] 앞면\n- [x] 상세: 0.25초\n- 그냥 글머리\n* [] 빈칸\n");
  CHECK(v.size() == 4); CHECK(v[0].group == "합친 뒤 (505)"); CHECK(v[0].title == "일섬"); CHECK(v[0].expect == "Miss가 뜸: 확인");
  CHECK(v[1].group == "504 화면" && v[1].expect.empty()); CHECK(v[2].status == "ok"); CHECK(v[3].group == "504 화면" && v[3].title == "빈칸");
  CHECK(parse_markdown("그냥 글").empty()); CHECK(parse_markdown("").empty()); CHECK(parse_markdown("- [ ] ").empty());

  Store s(dir / "b.json");
  auto rpc = [&](const char* b) { auto r = handle_mcp(s, b, nullptr); return r.body.empty() ? json() : json::parse(r.body); };
  CHECK(rpc("{") ["error"]["code"] == -32700); CHECK(rpc("[]")["error"]["code"] == -32600);
  CHECK(handle_mcp(s, R"({"jsonrpc":"2.0","method":"notifications/initialized"})", nullptr).http == 202);
  auto r = rpc(R"({"jsonrpc":"2.0","id":0,"method":"initialize","params":{"protocolVersion":"2025-06-18"}})");
  CHECK(r["result"]["protocolVersion"] == "2025-06-18"); CHECK(!r["result"].contains("resultType"));
  CHECK(rpc(R"({"jsonrpc":"2.0","id":0,"method":"initialize","params":{"protocolVersion":"1999"}})")["result"]["protocolVersion"] == "2025-11-25");
  r = rpc(R"({"jsonrpc":"2.0","id":"a","method":"server/discover","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28"}}})");
  CHECK(r["id"] == "a" && r["result"]["resultType"] == "complete" && r["result"]["supportedVersions"][0] == "2026-07-28");
  r = rpc(R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2099-01-01"}}})");
  CHECK(r["error"]["code"] == -32022);
  CHECK(rpc(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"x"}})")["error"]["code"] == -32602);
  CHECK(rpc(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"checklist_create","arguments":{}}})")["result"]["isError"] == true);
  CHECK(rpc(R"({"jsonrpc":"2.0","id":1,"method":"nope"})")["error"]["code"] == -32601);
  std::filesystem::remove_all(dir);
  std::puts(bad ? "FAILED" : "core ok");
  return bad != 0;
}
