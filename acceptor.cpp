// ============================================================================
// acceptor.cpp  -  Day 3 version (the simulated exchange)
//   * Day 3: checks Username/Password on Logon in fromAdmin()
//   * error handling: failures while processing an order produce a visible
//     reject (ExecutionReport 150=8, 39=8) instead of silence
//   * test hook: an order for symbol FAIL triggers the error path
//
// Config needed in acceptor.cfg ([SESSION] block):
//   ExpectedUsername=demo_user
//   ExpectedPassword=demo_pass
//
// Still NOT handled (Week 2): cancel/replace, partial fills, duplicate
// ClOrdID check, market prices, persistent OrderID/ExecID.
// ============================================================================

#include "quickfix/Application.h"
#include "quickfix/MessageCracker.h"
#include "quickfix/FileStore.h"
#include "quickfix/FileLog.h"
#include "quickfix/SocketAcceptor.h"
#include "quickfix/SessionSettings.h"
#include "quickfix/fix44/NewOrderSingle.h"
#include "quickfix/fix44/ExecutionReport.h"
#include <iostream>
#include <stdexcept>
#include <string>

class ExecApp : public FIX::Application, public FIX::MessageCracker {
    int id_ = 0;                              // source of OrderID / ExecID numbers
    const FIX::SessionSettings& settings_;    // used by fromAdmin() for credentials

public:
    explicit ExecApp(const FIX::SessionSettings& s) : settings_(s) {}

    // ------------------------------------------------------------------
    // FIX::Application callbacks (all run on QuickFIX threads)
    // ------------------------------------------------------------------
    void onCreate(const FIX::SessionID&) override {}
    void onLogon(const FIX::SessionID& s) override { std::cout << "Logon: " << s << "\n"; }
    void onLogout(const FIX::SessionID& s) override { std::cout << "Logout: " << s << "\n"; }
    void toAdmin(FIX::Message&, const FIX::SessionID&) override {}

    // Day 3: called for every incoming ADMIN message. We only check Logon.
    // Throwing FIX::RejectLogon makes QuickFIX send a Logout carrying our
    // text (tag 58) and disconnect. Do NOT swallow this exception.
    void fromAdmin(const FIX::Message& message, const FIX::SessionID& sid) override {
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
            std::cout << "Rejecting logon from " << sid << " (bad credentials)\n";
            throw FIX::RejectLogon("Invalid username or password");
        }
    }

    void toApp(FIX::Message&, const FIX::SessionID&) override {}

    // Business messages: crack() reads tag 35 and calls the matching onMessage().
    // A type we do not override (e.g. cancel 35=F) makes crack() throw
    // UnsupportedMessageType, and QuickFIX answers with a 35=j reject.
    void fromApp(const FIX::Message& m, const FIX::SessionID& s) override { crack(m, s); }

    // ------------------------------------------------------------------
    // 35=D NewOrderSingle
    // ------------------------------------------------------------------
    void onMessage(const FIX44::NewOrderSingle& o, const FIX::SessionID& s) override {
        // 1) Read the fields. A missing required tag throws FieldNotFound.
        //    We deliberately do NOT catch it: QuickFIX then sends a Reject
        //    (35=3) telling the client which tag is missing.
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

        // 2) Our own processing. Any unexpected failure here must produce a
        //    visible answer for the client, never silence.
        try {
            // Test hook: send "buy FAIL 10 5" to exercise the error path.
            if (symbol.getValue() == "FAIL")
                throw std::runtime_error("simulated failure (test hook)");

            int n = ++id_;                          // increment ONCE, reuse the number
            FIX44::ExecutionReport er(
                FIX::OrderID(std::to_string(n)),    // 37
                FIX::ExecID(std::to_string(n)),     // 17
                FIX::ExecType(FIX::ExecType_TRADE), // 150 = F, a fill
                FIX::OrdStatus(FIX::OrdStatus_FILLED), // 39 = 2
                side,
                FIX::LeavesQty(0),                  // 151
                FIX::CumQty(qty),                   // 14
                FIX::AvgPx(price));                 // 6
            er.set(clOrdID);
            er.set(symbol);
            er.set(qty);
            er.set(FIX::LastQty(qty));              // 32
            er.set(FIX::LastPx(price));             // 31
            FIX::Session::sendToTarget(er, s);
        }
        catch (const std::exception& e) {
            std::cerr << "Order " << clOrdID.getValue() << " failed: " << e.what() << "\n";

            // Tell the client: ExecutionReport with ExecType=Rejected, OrdStatus=Rejected,
            // and the reason in Text (58). This sending is itself guarded, because
            // an exception escaping a catch block would be worse than the first one.
            try {
                int n = ++id_;
                FIX44::ExecutionReport rej(
                    FIX::OrderID(std::to_string(n)),
                    FIX::ExecID(std::to_string(n)),
                    FIX::ExecType(FIX::ExecType_REJECTED),     // 150 = 8
                    FIX::OrdStatus(FIX::OrdStatus_REJECTED),   // 39 = 8
                    side,
                    FIX::LeavesQty(0),
                    FIX::CumQty(0),
                    FIX::AvgPx(0));
                rej.set(clOrdID);
                rej.set(symbol);
                rej.set(qty);
                rej.set(FIX::Text(e.what()));                  // 58
                FIX::Session::sendToTarget(rej, s);
            }
            catch (const std::exception& e2) {
                std::cerr << "Could not send reject for " << clOrdID.getValue()
                    << ": " << e2.what() << "\n";
            }
        }
    }
};

int main(int argc, char** argv) {
    try {
        FIX::SessionSettings settings(argc > 1 ? argv[1] : "acceptor.cfg");
        ExecApp app(settings);                      // Day 3: app needs the settings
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