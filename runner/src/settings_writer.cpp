// Writes settings edits on a thread of its own (nds_queue_settings_update).
#include "frontend.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {
class SettingsWriter {
public:
    ~SettingsWriter() { end(); }

    // Writes what is pending; the next edit starts the thread again.
    void end() {
        if (!thread.joinable()) return;
        {
            std::lock_guard<std::mutex> hold(lock);
            stop = true;
        }
        wake.notify_all();
        thread.join();
        stop = false;
    }

    void queue(const std::string& file,
               const std::vector<NdsSettingUpdate>& updates) {
        std::unique_lock<std::mutex> hold(lock);
        if (!pending.empty() && file != path) drain(hold);
        path = file;
        last = Clock::now();
        if (pending.empty()) first = last;
        for (const NdsSettingUpdate& update : updates) {
            const auto same = std::find_if(
                pending.begin(), pending.end(), [&](const NdsSettingUpdate& p) {
                    return p.section == update.section && p.key == update.key;
                });
            if (same == pending.end()) pending.push_back(update);
            else *same = update;
        }
        if (!thread.joinable()) {
            try {
                thread = std::thread([this] { run(); });
            } catch (const std::system_error&) {
                drain(hold);
                return;
            }
        }
        wake.notify_all();
    }

    void flush() {
        std::unique_lock<std::mutex> hold(lock);
        drain(hold);
    }

private:
    using Clock = std::chrono::steady_clock;

    // Until nothing is pending or being written. Lock held on both sides.
    void drain(std::unique_lock<std::mutex>& hold) {
        while (writing || !pending.empty()) {
            if (writing) idle.wait(hold);
            else write(hold);
        }
    }

    // Lets go of the lock while it writes, one at a time (`writing`).
    void write(std::unique_lock<std::mutex>& hold) {
        const std::vector<NdsSettingUpdate> updates =
            std::exchange(pending, {});
        const std::string file = path;
        writing = true;
        hold.unlock();
        std::string error;
        if (!nds_update_settings_file(file, updates, &error))
            std::fprintf(stderr, "[settings] could not save %s: %s\n",
                         file.c_str(), error.c_str());
        hold.lock();
        writing = false;
        idle.notify_all();
    }

    void run() {
        std::unique_lock<std::mutex> hold(lock);
        for (;;) {
            if (writing) {  // a flush, on its caller's thread
                idle.wait(hold);
                continue;
            }
            if (pending.empty()) {
                if (stop) return;
                wake.wait(hold);
                continue;
            }
            const auto due = std::min(last + std::chrono::seconds(1),
                                      first + std::chrono::seconds(5));
            if (!stop && Clock::now() < due) wake.wait_until(hold, due);
            else write(hold);
        }
    }

    std::mutex lock;
    std::condition_variable wake, idle;
    std::thread thread;
    std::string path;
    std::vector<NdsSettingUpdate> pending;
    Clock::time_point first, last;
    bool writing = false, stop = false;
};

SettingsWriter& writer() {
    static SettingsWriter instance;
    return instance;
}
}  // namespace

void nds_queue_settings_update(const std::string& path,
                               const std::vector<NdsSettingUpdate>& updates) {
    writer().queue(path, updates);
}

void nds_flush_settings_file() { writer().flush(); }
void nds_stop_settings_writer() { writer().end(); }
