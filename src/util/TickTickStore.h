#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

// Bidirectional TickTick task layer for the NSReaderOS agenda app.
//
// Unlike the read-only ICS feed, this uses the TickTick Open API so a task
// checked off on the device is written back to TickTick. The user supplies a
// personal API token (tp_...) in Settings; it is stored ONLY in a local SD
// config file, never in source, i18n, logs or the repository.
//
// On disk (under /.crosspoint/ticktick):
//   token.txt     the Bearer token, one line, entered locally by the user
//   tasks.json    [{id,pid,title,due,priority}] cached incomplete tasks
//   pending.txt   "pid|id" lines checked off offline, awaiting write-back
//
// API base: https://api.ticktick.com/open/v1 (international). No Premium or
// paid plan is required; the Open API is free for personal accounts.
class TickTickStore {
 public:
  struct Task {
    std::string id;        // taskId
    std::string pid;       // projectId
    std::string title;
    std::string dueDate;   // raw ISO string, e.g. 2026-12-08T09:00:00+0000
    int dayOrdinal = 0;    // local day for grouping/sorting (0 = no date)
    std::string timeText;  // "09:00" or "" for all-day/no date
    bool allDay = false;
    int priority = 0;
  };

  static constexpr size_t MAX_TOKEN_LENGTH = 256;
  static constexpr size_t MAX_RESPONSE = 512 * 1024;
  static constexpr size_t MAX_TASKS = 300;
  static constexpr const char* API_BASE = "https://api.ticktick.com/open/v1";

  // ---- local token config ----------------------------------------------
  static std::string tokenPath();
  static bool loadToken(std::string& token);
  static bool saveToken(const std::string& token);
  static bool hasToken();

  // ---- cached tasks -----------------------------------------------------
  static std::string cachePath();
  static bool loadTasks(std::vector<Task>& tasks);
  static bool saveTasks(const std::vector<Task>& tasks);

  // ---- offline completion queue ----------------------------------------
  static std::string pendingPath();
  // Appends "pid|id" if not already present. Returns true on success.
  static bool queueCompletion(const std::string& pid, const std::string& id);
  static bool loadPending(std::vector<std::pair<std::string, std::string>>& pending);
  static bool savePending(const std::vector<std::pair<std::string, std::string>>& pending);

  // ---- network ----------------------------------------------------------
  // Downloads projects + their tasks, replacing the cache. Returns task
  // count, or -1 on transport/auth/parse failure. `shouldAbort` is polled
  // during network waits. `session` is a caller-owned reusable TLS client.
  static int fetchTasks(void* session, const std::string& token, std::vector<Task>& tasks,
                        const std::function<bool()>& shouldAbort);

  // Completes one task on the server. Returns true on 2xx.
  static bool completeTask(void* session, const std::string& token, const std::string& pid,
                           const std::string& id, const std::function<bool()>& shouldAbort);

  // Replays the offline completion queue; removes each successfully synced
  // entry and returns the number still pending. `synced` receives successes.
  static int flushPending(void* session, const std::string& token, int& succeeded,
                          const std::function<bool()>& shouldAbort);

 private:
  static void ensureDir();
};
