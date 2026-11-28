// ============================================================================
// acceptor.cpp  -  Day 5 version (the simulated exchange)
//   * Day 3: Username/Password check in fromAdmin()
//   * error handling: failures produce a visible reject
//   * Day 5: every callback writes one line to app_acceptor.log (EventLog.h)
//
// Search for "// DAY 5" to see every line that was added today.
//
// Config needed in acceptor.cfg ([SESSION] block):
//   ExpectedUsername=demo_user
//   ExpectedPassword=demo_pass
// ============================================================================

#include "quickfix/Application.h"
#include "quickfix/MessageCracker.h"
#include "quickfix/FileStore.h"
#include "quickfix/FileLog.h"
#include "quickfix/SocketAcceptor.h"
#include "quickfix/SessionSettings.h"
#include "quickfix/fix44/NewOrderSingle.h"
#include "quickfix/fix44/ExecutionReport.h"
#include "EventLog.h"                                  // DAY 5
#include <iostream>
#include <stdexcept>
#include <string>

class ExecApp : public FIX::Application, public FIX::MessageCracker {
    int id_ = 0;
    const FIX::SessionSettings& settings_;
    EventLog log_;     //{ "app_acceptor.log" };                 

public:
    //explicit ExecApp(const FIX::SessionSettings& s) : settings_(s) {}
    ExecApp(const FIX::SessionSettings& s, const std::string& logPath)
        : settings_(s), log_(logPath) {
    }

    // ------------------------------------------------------------------
    // FIX::Application callbacks
    // ------------------------------------------------------------------
    void onCreate(const FIX::SessionID&) override {}

    void onLogon(const FIX::SessionID& s) override {
        log_.write("EVENT", s.toString(), "logon");    // DAY 5
        std::cout << "Logon: " << s << "\n";
    }

    void onLogout(const FIX::SessionID& s) override {
        log_.write("EVENT", s.toString(), "logout");   // DAY 5
        std::cout << "Logout: " << s << "\n";
    }

    // Outgoing admin messages (our Logon reply, Heartbeats, Logout ...)
    void toAdmin(FIX::Message& m, const FIX::SessionID& sid) override {
        log_.write("OUT-ADM", sid.toString(), EventLog::summary(m));   // DAY 5
    }

    // Incoming admin messages. The log line comes FIRST, so a logon that is
    // rejected below still leaves a trace in the log.
    void fromAdmin(const FIX::Message& message, const FIX::SessionID& sid) override {
        log_.write("IN-ADM", sid.toString(), EventLog::summary(message)); // DAY 5

        FIX::MsgType msgType;
        message.getHeader().getField(msgType);
        if (msgType.getValue() != FIX::MsgType_Logon) return;

        const FIX::Dictionary& d = settings_.get(sid);
        std::string user = message.isSetField(FIX::FIELD::Username)
            ? message.getField(FIX::FIELD::Username) : "";
        std::string pass = message.isSetField(FIX::FIELD::Password)
            ? message.getField(FIX::FIELD::Password) : "";
        if (user != d.getString("ExpectedUsername") ||
            pass != d.getString("ExpectedPassword")) {
            log_.write("EVENT", sid.toString(), "logon REJECTED: bad credentials"); // DAY 5
            std::cout << "Rejecting logon from " << sid << " (bad credentials)\n";
            throw FIX::RejectLogon("Invalid username or password");
        }
    }

    // Outgoing business message (our ExecutionReports).
    // Later (Week 3) this is where a PossDup guard goes.
    void toApp(FIX::Message& m, const FIX::SessionID& sid) override {
        log_.write("OUT", sid.toString(), EventLog::summary(m));       // DAY 5
    }

    // Incoming business message: log it, then route it with crack().
    void fromApp(const FIX::Message& m, const FIX::SessionID& sid) override {
        log_.write("IN", sid.toString(), EventLog::summary(m));        // DAY 5
        crack(m, sid);
    }

    // ------------------------------------------------------------------
    // 35=D NewOrderSingle
    // ------------------------------------------------------------------
    void onMessage(const FIX44::NewOrderSingle& o, const FIX::SessionID& s) override {
        // Missing required tags throw FieldNotFound; QuickFIX sends the Reject.
        FIX::ClOrdID clOrdID;
        FIX::Symbol symbol;
        FIX::Side side;
        FIX::OrderQty qty;
        FIX::Price price(0);
        o.get(clOrdID);
        o.get(symbol);
        o.get(side);
        o.get(qty);
        if (o.isSetField(FIX::FIELD::Price)) o.get(price);

        std::cout << "Order received: " << o.toString() << "\n";

        try {
            if (symbol.getValue() == "FAIL")           // test hook: "buy FAIL 10 5"
                throw std::runtime_error("simulated failure (test hook)");

            int n = ++id_;
            FIX44::ExecutionReport er(
                FIX::OrderID(std::to_string(n)),
                FIX::ExecID(std::to_string(n)),
                FIX::ExecType(FIX::ExecType_TRADE),
                FIX::OrdStatus(FIX::OrdStatus_FILLED),
                side,
                FIX::LeavesQty(0),
                FIX::CumQty(qty),
                FIX::AvgPx(price));
            er.set(clOrdID);
            er.set(symbol);
            er.set(qty);
            er.set(FIX::LastQty(qty));
            er.set(FIX::LastPx(price));
            FIX::Session::sendToTarget(er, s);

            log_.write("STATE", s.toString(), clOrdID.getValue() + " -> Filled");  // DAY 5
        }
        catch (const std::exception& e) {
            std::cerr << "Order " << clOrdID.getValue() << " failed: " << e.what() << "\n";
            log_.write("ERROR", s.toString(), clOrdID.getValue() + " " + e.what()); // DAY 5

            try {
                int n = ++id_;
                FIX44::ExecutionReport rej(
                    FIX::OrderID(std::to_string(n)),
                    FIX::ExecID(std::to_string(n)),
                    FIX::ExecType(FIX::ExecType_REJECTED),
                    FIX::OrdStatus(FIX::OrdStatus_REJECTED),
                    side,
                    FIX::LeavesQty(0),
                    FIX::CumQty(0),
                    FIX::AvgPx(0));
                rej.set(clOrdID);
                rej.set(symbol);
                rej.set(qty);
                rej.set(FIX::Text(e.what()));
                FIX::Session::sendToTarget(rej, s);
            }
            catch (const std::exception& e2) {
                std::cerr << "Could not send reject for " << clOrdID.getValue()
                    << ": " << e2.what() << "\n";
                log_.write("ERROR", s.toString(),
                    "reject send failed for " + clOrdID.getValue() + ": " + e2.what()); // DAY 5
            }
        }
    }
};

int main(int argc, char** argv) {
    try {
        FIX::SessionSettings settings(argc > 1 ? argv[1] : "acceptor.cfg");
        const FIX::Dictionary& defaults = settings.get();   // the [DEFAULT] section
        std::string appLog = defaults.has("AppLogFile")
            ? defaults.getString("AppLogFile") : "app_acceptor.log";
        ExecApp app(settings, appLog);

        //ExecApp app(settings);
        FIX::FileStoreFactory store(settings);
        FIX::FileLogFactory log(settings);
        FIX::SocketAcceptor acceptor(app, store, settings, log);
        acceptor.start();
        std::cout << "Acceptor running. Press Enter to quit.\n";
        std::cin.get();
        acceptor.stop();
    }
    catch (std::exception& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
}