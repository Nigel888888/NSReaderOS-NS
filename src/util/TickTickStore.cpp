#include "TickTickStore.h"

#ifdef RICKYOS_PRODUCT

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HalStorage.h>
#include <Logging.h>
#include <SecureHttpClient.h>
#include <WiFi.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <utility>

#include "PluginHttp.h"
#include "network/HttpDownloader.h"
#include "TimeUtils.h"

namespace {

constexpr const char* TICKTICK_DIR = "/.crosspoint/ticktick";

void ensureDir() {
  if (!Storage.exists(TICKTICK_DIR)) Storage.mkdir(TICKTICK_DIR);
}

std::string trim(const std::string& s) {
  size_t b = 0, e = s.size();
  while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return s.substr(b, e - b);
}

std::string truncateUtf8(const std::string& text, const size_t limit) {
  if (text.size() <= limit) return text;
  size_t end = limit;
  while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) --end;
  return text.substr(0, end);
}

// Two digits from 0..59.
std::string twoDigits(const unsigned v) {
  char buf[4];
  std::snprintf(buf, sizeof(buf), "%02u", v);
  return std::string(buf);
}

// Parse "2026-12-08T09:00:00+0000" (or with Z / fractional seconds) into a
// local day ordinal + HH:MM text. TickTick emits ISO-8601 with an offset.
// The offset is honoured: the wall time in the string is converted to the
// device timezone, matching how the ICS layer treats UTC events.
bool parseDueDate(const std::string& value, int& dayOrdinal, std::string& timeText, bool& allDay) {
  dayOrdinal = 0;
  timeText.clear();
  allDay = true;
  if (value.size() < 10) return false;
  int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
  if (std::sscanf(value.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &se) < 3) return false;
  if (mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 || mi < 0 || mi > 59) return false;

  const bool hasTime = value.size() > 10 && value[10] == 'T';
  if (!hasTime) {
    dayOrdinal = static_cast<int>(TimeUtils::getDayOrdinalForDate(y, static_cast<unsigned>(mo), static_cast<unsigned>(d)));
    return dayOrdinal != 0;
  }

  // Read the UTC offset suffix (+HHMM / -HHMM). 'Z' means zero.
  int offsetMinutes = 0;
  const size_t plus = value.find('+', 10);
  const size_t minus = value.find('-', 10);
  size_t signPos = std::string::npos;
  bool negative = false;
  if (plus != std::string::npos) signPos = plus;
  else if (minus != std::string::npos) { signPos = minus; negative = true; }
  else if (value.find('Z', 10) != std::string::npos) signPos = std::string::npos;
  else return false;  // no timezone: refuse rather than guess

  if (signPos != std::string::npos && signPos + 5 <= value.size()) {
    int oh = 0, om = 0;
    if (std::sscanf(value.c_str() + signPos + 1, "%2d%2d", &oh, &om) == 2) {
      offsetMinutes = oh * 60 + om;
      if (negative) offsetMinutes = -offsetMinutes;
    }
  }

  // Convert the stated local wall time to UTC epoch, then to device-local day.
  // Civil-to-days (Howard Hinnant), days since 1970-01-01.
  int yy = y - (mo <= 2 ? 1 : 0);
  const int era = (yy >= 0 ? yy : yy - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(yy - era * 400);
  const unsigned mp = static_cast<unsigned>(mo > 2 ? mo - 3 : mo + 9);
  const unsigned doy = (153 * mp + 2) / 5 + static_cast<unsigned>(d) - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  const int64_t days = static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
  int64_t epoch = days * 86400 + h * 3600 + mi * 60 + se - static_cast<int64_t>(offsetMinutes) * 60;
  if (epoch < 0 || epoch > UINT32_MAX) return false;

  const uint32_t localDay = TimeUtils::getLocalDayOrdinal(static_cast<uint32_t>(epoch));
  if (localDay == 0) return false;
  std::tm local{};
  if (TimeUtils::getLocalDateTime(static_cast<uint32_t>(epoch), local)) {
    timeText = twoDigits(static_cast<unsigned>(local.tm_hour)) + ":" +
               twoDigits(static_cast<unsigned>(local.tm_min));
  }
  dayOrdinal = static_cast<int>(localDay);
  allDay = timeText.empty();
  return true;
}

freeink::SecureHttpClient* asSession(void* session) {
  return static_cast<freeink::SecureHttpClient*>(session);
}

}  // namespace

std::string TickTickStore::tokenPath() { return std::string(TICKTICK_DIR) + "/token.txt"; }
std::string TickTickStore::cachePath() { return std::string(TICKTICK_DIR) + "/tasks.json"; }
std::string TickTickStore::pendingPath() { return std::string(TICKTICK_DIR) + "/pending.txt"; }

void TickTickStore::ensureDir() {
  if (!Storage.exists(TICKTICK_DIR)) Storage.mkdir(TICKTICK_DIR);
}

bool TickTickStore::loadToken(std::string& token) {
  token.clear();
  std::string text;
  if (!Storage.readFileToString("TKTK", tokenPath().c_str(), MAX_TOKEN_LENGTH + 1, text)) {
    LOG_ERR("TKTK", "no token file at %s", tokenPath().c_str());
    return false;
  }
  token = trim(text);
  LOG_INF("TKTK", "token loaded: len=%d prefix=%s", (int)token.size(),
          token.size() >= 3 ? token.substr(0, 3).c_str() : "");
  return !token.empty();
}

bool TickTickStore::saveToken(const std::string& token) {
  const std::string value = trim(token);
  if (value.empty() || value.size() > MAX_TOKEN_LENGTH) return false;
  ensureDir();
  if (!Storage.writeFile(tokenPath().c_str(), String(value.c_str()))) return false;
  return true;
}

bool TickTickStore::hasToken() {
  std::string token;
  return loadToken(token);
}

bool TickTickStore::loadTasks(std::vector<Task>& tasks) {
  tasks.clear();
  std::string json;
  if (!Storage.readFileToString("TKTK", cachePath().c_str(), MAX_RESPONSE, json) || json.empty()) return false;
  JsonDocument doc;
  if (deserializeJson(doc, json) != DeserializationError::Ok) return false;
  JsonArray arr = doc.as<JsonArray>();
  if (arr.isNull()) return false;
  for (JsonObject item : arr) {
    Task t;
    t.id = item["id"] | "";
    t.pid = item["pid"] | "";
    if (t.id.empty() || t.pid.empty()) continue;
    t.title = truncateUtf8(item["title"] | "", 160);
    t.dueDate = item["due"] | "";
    t.dayOrdinal = item["day"] | 0;
    t.timeText = item["time"] | "";
    t.allDay = item["allDay"] | false;
    t.priority = item["priority"] | 0;
    if (t.title.empty()) t.title = "(untitled)";
    tasks.push_back(std::move(t));
    if (tasks.size() >= MAX_TASKS) break;
  }
  return true;
}

bool TickTickStore::saveTasks(const std::vector<Task>& tasks) {
  ensureDir();
  JsonDocument doc;
  JsonArray arr = doc.to<JsonArray>();
  for (const auto& t : tasks) {
    JsonObject item = arr.add<JsonObject>();
    item["id"] = t.id.c_str();
    item["pid"] = t.pid.c_str();
    item["title"] = t.title.c_str();
    item["due"] = t.dueDate.c_str();
    item["day"] = t.dayOrdinal;
    item["time"] = t.timeText.c_str();
    item["allDay"] = t.allDay;
    item["priority"] = t.priority;
  }
  String out;
  serializeJson(doc, out);
  return Storage.writeFile(cachePath().c_str(), out);
}

bool TickTickStore::queueCompletion(const std::string& pid, const std::string& id) {
  if (pid.empty() || id.empty()) return false;
  std::vector<std::pair<std::string, std::string>> pending;
  loadPending(pending);
  for (const auto& p : pending) {
    if (p.first == pid && p.second == id) return true;  // already queued
  }
  pending.emplace_back(pid, id);
  return savePending(pending);
}

bool TickTickStore::loadPending(std::vector<std::pair<std::string, std::string>>& pending) {
  pending.clear();
  std::string text;
  if (!Storage.readFileToString("TKTK", pendingPath().c_str(), 16 * 1024, text)) return false;
  size_t pos = 0;
  while (pos < text.size()) {
    const size_t nl = text.find('\n', pos);
    std::string line = trim(text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
    pos = (nl == std::string::npos) ? text.size() : nl + 1;
    if (line.empty()) continue;
    const size_t bar = line.find('|');
    if (bar == std::string::npos) continue;
    pending.emplace_back(line.substr(0, bar), line.substr(bar + 1));
  }
  return true;
}

bool TickTickStore::savePending(const std::vector<std::pair<std::string, std::string>>& pending) {
  ensureDir();
  String out;
  for (const auto& p : pending) {
    out += p.first.c_str();
    out += "|";
    out += p.second.c_str();
    out += "\n";
  }
  return Storage.writeFile(pendingPath().c_str(), out);
}

bool TickTickStore::completeTask(void* session, const std::string& token, const std::string& pid,
                                 const std::string& id, const std::function<bool()>& shouldAbort) {
  if (token.empty() || pid.empty() || id.empty()) return false;
  if (WiFi.status() != WL_CONNECTED) return false;
  if (!HttpDownloader::hasMemoryForTls()) return false;

  pluginhttp::Headers headers;
  headers.emplace_back("Authorization", "Bearer " + token);
  headers.emplace_back("Content-Type", "application/json");

  const std::string url = std::string(API_BASE) + "/project/" + pid + "/task/" + id + "/complete";
  String response;
  const int status = pluginhttp::request(asSession(session), url, "POST", "", headers, response, 4096, nullptr,
                                         shouldAbort);
  return status >= 200 && status < 300;
}

int TickTickStore::fetchTasks(void* session, const std::string& token, std::vector<Task>& tasks,
                              const std::function<bool()>& shouldAbort) {
  tasks.clear();
  LOG_INF("TKTK", "fetch start: tokenLen=%d wifi=%d", (int)token.size(),
          (int)(WiFi.status() == WL_CONNECTED));
  if (token.empty()) return -1;
  if (WiFi.status() != WL_CONNECTED) return -1;
  if (!HttpDownloader::hasMemoryForTls()) {
    LOG_ERR("TKTK", "TLS preflight rejected");
    return -1;
  }

  pluginhttp::Headers headers;
  headers.emplace_back("Authorization", "Bearer " + token);
  headers.emplace_back("Content-Type", "application/json");

  // Step 1: list projects.
  const std::string projectsUrl = std::string(API_BASE) + "/project";
  String projectsResponse;
  const int projectStatus = pluginhttp::request(asSession(session), projectsUrl, "GET", "", headers,
                                                projectsResponse, MAX_RESPONSE, nullptr, shouldAbort);
  LOG_INF("TKTK", "GET /project: http=%d bytes=%d", projectStatus, (int)projectsResponse.length());
  if (projectStatus < 200 || projectStatus >= 300) {
    LOG_ERR("TKTK", "project list failed: %d", projectStatus);
    return -1;
  }
  JsonDocument projectsDoc;
  if (deserializeJson(projectsDoc, projectsResponse) != DeserializationError::Ok) {
    LOG_ERR("TKTK", "project JSON parse failed");
    return -1;
  }
  JsonArray projects = projectsDoc.as<JsonArray>();
  if (projects.isNull()) {
    LOG_ERR("TKTK", "project JSON is not an array");
    return -1;
  }
  LOG_INF("TKTK", "projects count=%d", (int)projects.size());

  // Fetch tasks from one project data endpoint. `endpointPid` is the path
  // segment ("inbox" or a real project id); the canonical project id used for
  // write-back comes from the response's project.id (inbox = "inbox{userId}").
  auto fetchOne = [&](const char* endpointPid) {
    if (shouldAbort && shouldAbort()) { LOG_ERR("TKTK", "aborted during projects"); return; }
    const std::string dataUrl = std::string(API_BASE) + "/project/" + endpointPid + "/data";
    String dataResponse;
    const int status = pluginhttp::request(asSession(session), dataUrl, "GET", "", headers, dataResponse,
                                           MAX_RESPONSE, nullptr, shouldAbort);
    if (status < 200 || status >= 300) {
      LOG_ERR("TKTK", "project %.8s data http=%d", endpointPid, status);
      return;
    }
    JsonDocument doc;
    if (deserializeJson(doc, dataResponse) != DeserializationError::Ok) {
      LOG_ERR("TKTK", "project %.8s data JSON parse failed", endpointPid);
      return;
    }
    const char* rawPid = doc["project"]["id"];
    const char* usePid = (rawPid && *rawPid) ? rawPid : endpointPid;
    JsonArray taskArr = doc["tasks"];
    if (taskArr.isNull()) {
      LOG_INF("TKTK", "project %.8s has no tasks array", endpointPid);
      return;
    }
    int total = 0, active = 0, done = 0;
    for (JsonObject item : taskArr) {
      ++total;
      const char* id = item["id"];
      if (!id || !*id) continue;
      const int statusCode = item["status"] | 0;
      if (statusCode != 0) { ++done; continue; }  // 0 = normal/incomplete; 2 = completed
      ++active;
      Task t;
      t.id = id;
      t.pid = usePid;
      t.title = truncateUtf8(item["title"] | "", 160);
      if (t.title.empty()) t.title = "(untitled)";
      t.dueDate = item["dueDate"] | "";
      t.priority = item["priority"] | 0;
      t.allDay = item["isAllDay"] | false;
      parseDueDate(t.dueDate, t.dayOrdinal, t.timeText, t.allDay);
      tasks.push_back(std::move(t));
      if (tasks.size() >= MAX_TASKS) break;
    }
    LOG_INF("TKTK", "project %.8s: total=%d active=%d done=%d", usePid, total, active, done);
  };

  // Step 2a: Inbox. Per TickTick Open API, the inbox project does NOT appear
  // in GET /project and must be fetched from /project/inbox/data separately.
  // New tasks created on the web/app default to the inbox, so skipping it
  // makes freshly added to-dos invisible on the device.
  fetchOne("inbox");

  // Step 2b: every normal project returned by GET /project.
  for (JsonObject project : projects) {
    if (tasks.size() >= MAX_TASKS) break;
    const char* pid = project["id"];
    if (!pid || !*pid) continue;
    if (std::strncmp(pid, "inbox", 5) == 0) continue;  // already fetched above
    fetchOne(pid);
  }

  // Merge in offline-pending ids so they stay hidden until write-back.
  std::vector<std::pair<std::string, std::string>> pending;
  loadPending(pending);
  const size_t beforeHide = tasks.size();
  tasks.erase(std::remove_if(tasks.begin(), tasks.end(), [&pending](const Task& t) {
                for (const auto& p : pending) {
                  if (p.first == t.pid && p.second == t.id) return true;
                }
                return false;
              }),
              tasks.end());
  LOG_INF("TKTK", "fetch done: active=%d hiddenByPending=%d saved=%d", (int)beforeHide,
          (int)(beforeHide - tasks.size()), (int)tasks.size());

  saveTasks(tasks);
  return static_cast<int>(tasks.size());
}

int TickTickStore::flushPending(void* session, const std::string& token, int& succeeded,
                                const std::function<bool()>& shouldAbort) {
  succeeded = 0;
  std::vector<std::pair<std::string, std::string>> pending;
  if (!loadPending(pending) || pending.empty()) return 0;
  if (token.empty() || WiFi.status() != WL_CONNECTED) return static_cast<int>(pending.size());

  std::vector<std::pair<std::string, std::string>> remaining;
  for (const auto& p : pending) {
    if (shouldAbort && shouldAbort()) { remaining.push_back(p); continue; }
    if (completeTask(session, token, p.first, p.second, shouldAbort)) ++succeeded;
    else remaining.push_back(p);
  }
  savePending(remaining);
  return static_cast<int>(remaining.size());
}

#endif  // RICKYOS_PRODUCT
