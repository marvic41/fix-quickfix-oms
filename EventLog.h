#pragma once
// ============================================================================
// EventLog.h  -  Day 5: your OWN application log, separate from QuickFIX's logs
//
// One line per event:
//   20261111-17:36:03.606 OUT  FIX.4.4:CLIENT->EXEC 35=D 34=2 11=ORD..._1 55=AAPL
//
// Why have it?
//   * QuickFIX's messages log is raw. This log says what YOUR code did.
//   * You choose what to record (ClOrdID, state changes, failures).
//   * It never contains passwords: summary() copies only a fixed list of tags.
//
// Thread safety: write() takes a mutex, so the main thread and QuickFIX's
// threads can all log at the same time.
// ============================================================================

#include "quickfix/Message.h"
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <mutex>
#include <string>

class EventLog {
    std::mutex m_;
    std::ofstream f_;

    static std::string nowUtc() {
        using namespace std::chrono;
        auto now = system_clock::now();
        auto ms = duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000;
        std::time_t t = system_clock::to_time_t(now);
        std::tm tm{};
#ifdef _WIN32
        gmtime_s(&tm, &t);            // Windows
#else
        gmtime_r(&t, &tm);            // Linux / WSL
#endif
        char buf[32];
        std::strftime(buf, sizeof buf, "%Y%m%d-%H:%M:%S", &tm);
        char out[48];
        std::snprintf(out, sizeof out, "%s.%03d", buf, static_cast<int>(ms));
        return out;
    }

public:
    // Appends to the file, so several runs end up in one log.
    explicit EventLog(const std::string& path) : f_(path, std::ios::app) {}

    // dir: "IN", "OUT", "IN-ADM", "OUT-ADM", "STATE", "EVENT" ... (your choice)
    void write(const std::string& dir, const std::string& session, const std::string& text) {
        std::string line = nowUtc() + " " + dir + " " + session + " " + text + "\n";
        std::lock_guard<std::mutex> lk(m_);
        f_ << line;
        f_.flush();                   // flush each line: the log survives a crash
    }

    // A short one-line summary of a FIX message (no passwords, no full body).
    static std::string summary(const FIX::Message& m) {
        std::string s;
        const FIX::Header& h = m.getHeader();
        if (h.isSetField(FIX::FIELD::MsgType))     s += "35=" + h.getField(FIX::FIELD::MsgType);
        if (h.isSetField(FIX::FIELD::MsgSeqNum))   s += " 34=" + h.getField(FIX::FIELD::MsgSeqNum);
        if (h.isSetField(FIX::FIELD::PossDupFlag)) s += " 43=" + h.getField(FIX::FIELD::PossDupFlag);
        static const int tags[] = {
            FIX::FIELD::ClOrdID, FIX::FIELD::OrigClOrdID, FIX::FIELD::Symbol,
            FIX::FIELD::OrdStatus, FIX::FIELD::ExecType, FIX::FIELD::CumQty,
            FIX::FIELD::Text
        };
        for (int t : tags)
            if (m.isSetField(t)) s += " " + std::to_string(t) + "=" + m.getField(t);
        return s;
    }
};
