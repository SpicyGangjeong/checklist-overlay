// 화면과 무관한 핵심부: 목록 저장, MCP, REST. Windows와 Linux에서 모두 빌드된다.
#pragma once
#include <functional>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>
#include "../third_party/json.hpp"

namespace cl {
using json = nlohmann::ordered_json;
inline constexpr const char* kName = "ChecklistOverlay";
inline constexpr const char* kVersion = "1.0.2";
inline constexpr int kDefaultPort = 47800;

// status: pending | ok | problem | skipped
struct Item {
  int id = 0;
  std::string group, title, expect, ref, note, status = "pending", checked_at, recheck_reason;
  bool done() const { return status != "pending"; }
};
struct List {
  std::string id, title, project, source, ref, created_at;
  bool archived = false;
  int next_item = 1;
  long long rev = 0;
  std::vector<Item> items;
  const Item* first_pending() const;
  int count(const std::string& status) const;
  bool finished() const { return !items.empty() && !first_pending(); }
};

// 요청이 잘못됐을 때. http는 REST 응답 코드로 쓴다.
struct ApiError : std::runtime_error {
  int http;
  ApiError(int h, const std::string& m) : std::runtime_error(m), http(h) {}
};

class Store {
 public:
  explicit Store(std::filesystem::path file);
  std::function<void()> on_change;  // 다른 스레드에서 불릴 수 있다

  std::vector<List> snapshot() const;
  std::string load_warning() const { return load_warning_; }
  std::string save_error() const;

  // 에이전트와 화면이 함께 쓰는 동작. 인자는 MCP 도구의 arguments와 같다.
  json create(const json& args);
  json add_items(const json& args);
  json update_item(const json& args);
  json results(const json& args) const;
  json lists(const json& args) const;
  json archive(const json& args);

  // 사람만 하는 동작. 에이전트에는 열어 주지 않는다.
  bool mark(const std::string& list, int item, const std::string& status, std::string at = "");
  bool set_note(const std::string& list, int item, const std::string& note);
  std::string add_list(List list);

 private:
  List& need(const json& args);
  const List& need(const json& args) const { return const_cast<Store*>(this)->need(args); }
  void commit(List* touched);
  std::filesystem::path file_;
  std::vector<List> lists_;
  long long rev_ = 0;
  int next_list_ = 1;
  std::string load_warning_, save_error_;
  mutable std::mutex m_;
};

std::string now_iso();
std::vector<Item> parse_markdown(const std::string& text);
std::string to_markdown(const List& list);
bool write_atomic(const std::filesystem::path& file, const std::string& data);
std::string dump(const json& j, int indent = -1);

// JSON-RPC 한 건을 처리한다. body가 비면 본문 없이 응답한다.
struct Reply { int http = 200; std::string body; };
using Header = std::function<std::string(const char*)>;  // 없으면 빈 문자열
Reply handle_mcp(Store& store, const std::string& body, const Header* http_headers);

class Server {
 public:
  Server(Store& store, std::string token);
  ~Server();
  bool start(int port);  // 127.0.0.1에만 연다
  void stop();
 private:
  struct Impl;
  std::unique_ptr<Impl> p_;
};

// stdio 중계에서 쓰는 클라이언트
bool ping(int port);
bool post_stdio(int port, const std::string& token, const std::string& line, Reply& out);
}  // namespace cl
