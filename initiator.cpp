// ============================================================================
// initiator.cpp  -  Day 3 version
//   * interactive console (buy / sell / cancel / orders / quit)
//   * Username/Password added to the Logon in toAdmin()
//   * error handling: sends are wrapped in try/catch, failures are visible
//
// Config needed in initiator.cfg ([SESSION] block):
//   Username=demo_user
//   Password=demo_pass
// ============================================================================

#include "quickfix/Application.h"
#include "quickfix/MessageCracker.h"
#include "quickfix/FileStore.h"
#include "quickfix/FileLog.h"
#include "quickfix/SocketInitiator.h"
#include "quickfix/SessionSettings.h"
#include "quickfix/fix44/NewOrderSingle.h"
#include "quickfix/fix44/OrderCancelRequest.h"
#include "quickfix/fix44/ExecutionReport.h"
#include "quickfix/fix44/OrderCancelReject.h"
#include "quickfix/fix44/BusinessMessageReject.h"
#include <algorithm>
#include <ctime>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>

#include "EventLog.h"

// Replace the invisible SOH separator (0x01) with '|' for display.
static std::string pretty(std::string s) {
    std::replace(s.begin(), s.end(), '\x01', '|');
    return s;
}

static std::string num(double v) { 
    std::ostringstream o; 
    o << v; 
    return o.str(); 
}

// Tag 39 (OrdStatus) -> readable word.
static const char* statusText(char st) {
    switch (st) {
    case '0': return "New";
    case '1': return "PartiallyFilled";
    case '2': return "Filled";
    case '4': return "Canceled";
    case '5': return "Replaced";
    case '6': return "PendingCancel";
    case '8': return "Rejected";
    case 'A': return "PendingNew";
    case 'E': return "PendingReplace";
    default:  return "?";
    }
}

// Our own record of an order (the order store of this mini OMS).
struct Order {
    std::string symbol;
    char   side = '1';     // '1' Buy, '2' Sell (tag 54)
    double qty = 0;       // tag 38
    double price = 0;       // tag 44, 0 = market order
    double cumQty = 0;       // tag 14
    std::string status = "Sent";
};

class ClientApp : public FIX::Application, public FIX::MessageCracker {
    // ---- state shared between the main thread and QuickFIX threads ----
    std::mutex mtx_;                          // protects everything in this block
    FIX::SessionID sid_;
    bool loggedOn_ = false;
    std::map<std::string, Order> orders_;     // key = ClOrdID (tag 11)
    long long counter_ = 0;
    std::string prefix_ = "ORD" + std::to_string(std::time(nullptr)) + "_";

    // ---- read-only after construction, so no lock needed ----
    const FIX::SessionSettings& settings_;    // used by toAdmin() for credentials
    EventLog log_;  //{ "app_initiator.log" };

    // Called when a send failed: the order must not stay "Sent" forever.
    void markFailed(const std::string& id, const std::string& why) {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            auto it = orders_.find(id);
            if (it != orders_.end()) it->second.status = "SendFailed";
        }
        std::cout << "Send FAILED for " << id << ": " << why << "\n";
    }

public:
    //explicit ClientApp(const FIX::SessionSettings& s) : settings_(s) {}
    ClientApp(const FIX::SessionSettings& s, const std::string& logPath)
        : settings_(s), log_(logPath) {
    }

    // ------------------------------------------------------------------
    // FIX::Application callbacks (run on QuickFIX threads)
    // ------------------------------------------------------------------
    void onCreate(const FIX::SessionID&) override {}

    void onLogon(const FIX::SessionID& s) override {
        std::lock_guard<std::mutex> lk(mtx_);
        sid_ = s;
        loggedOn_ = true;
        log_.write("EVENT", s.toString(), "logon");
        std::cout << "\n[Logon] " << s << "\n> " << std::flush;
    }

    void onLogout(const FIX::SessionID& s) override {
        std::lock_guard<std::mutex> lk(mtx_);
        loggedOn_ = false;
        log_.write("EVENT", s.toString(), "logout");
        std::cout << "\n[Logout] " << s << "\n> " << std::flush;
    }

    // called just before an ADMIN message is sent.
    // For a Logon (35=A) we add Username (553) and Password (554).
    void toAdmin(FIX::Message& message, const FIX::SessionID& sid) override {
        log_.write("OUT-ADM", sid.toString(), EventLog::summary(message));
        FIX::MsgType msgType;
        message.getHeader().getField(msgType);
        if (msgType.getValue() == FIX::MsgType_Logon) {
            const FIX::Dictionary& d = settings_.get(sid);   // this session's settings
            if (d.has("Username")) message.setField(FIX::Username(d.getString("Username")));
            if (d.has("Password")) message.setField(FIX::Password(d.getString("Password")));
        }
    }

    // Incoming admin messages. Nothing to do on the client side yet.
    void fromAdmin(const FIX::Message& m, const FIX::SessionID& sid) override {
        log_.write("IN-ADM", sid.toString(), EventLog::summary(m));
    }
    // Business messages. toApp could veto stale orders later (DoNotSend).
    void toApp(FIX::Message& m, const FIX::SessionID& sid) override {
        log_.write("OUT", sid.toString(), EventLog::summary(m));
    }
    void fromApp(const FIX::Message& m, const FIX::SessionID& sid) override {
        log_.write("IN", sid.toString(), EventLog::summary(m));
        crack(m, sid);
    }

    // ------------------------------------------------------------------
    // Incoming business messages
    // ------------------------------------------------------------------
    void onMessage(const FIX44::ExecutionReport& er, const FIX::SessionID&) override {
        // get() throws FieldNotFound if a required tag is missing. We let it
        // propagate: QuickFIX then sends a Reject (35=3) for us.
        FIX::ClOrdID cl;
        FIX::OrdStatus st;
        er.get(cl);
        er.get(st);
        FIX::CumQty cq(0);
        if (er.isSetField(FIX::FIELD::CumQty)) er.get(cq);
        {
            std::lock_guard<std::mutex> lk(mtx_);
            auto it = orders_.find(cl.getValue());
            if (it != orders_.end()) {
                it->second.status = statusText(st.getValue());
                //log_.write("STATE", "", cl.getValue() + " -> " + statusText(st.getValue()) +
                  //  " cum=" + std::to_string(cq.getValue()));
                log_.write("STATE", "", cl.getValue() + " -> " + statusText(st.getValue()) +
                    " cum=" + num(cq.getValue()));
                it->second.cumQty = cq.getValue();
            }
        }
        std::cout << "\n[ExecReport] " << cl.getValue() << " -> " << statusText(st.getValue())
            << " cumQty=" << num(cq.getValue()) << "\n  " << pretty(er.toString()) << "\n> " << std::flush;
    }

    void onMessage(const FIX44::OrderCancelReject& r, const FIX::SessionID&) override {
        std::cout << "\n[CancelReject] " << pretty(r.toString()) << "\n> " << std::flush;
    }

    // Must be handled, or two sides can answer each other with rejects forever.
    void onMessage(const FIX44::BusinessMessageReject& r, const FIX::SessionID&) override {
        std::cout << "\n[BusinessReject] " << pretty(r.toString()) << "\n> " << std::flush;
    }

    // ------------------------------------------------------------------
    // Commands from the console (main thread)
    // ------------------------------------------------------------------
    void sendOrder(char side, const std::string& sym, double qty, double price) {
        std::string id;
        FIX::SessionID sid;
        {   // locked section: touch only our own data, then release
            std::lock_guard<std::mutex> lk(mtx_);
            if (!loggedOn_) { std::cout << "Not logged on.\n"; return; }
            id = prefix_ + std::to_string(++counter_);
            sid = sid_;
            Order o; o.symbol = sym; o.side = side; o.qty = qty; o.price = price;
            orders_[id] = o;
        }   // mutex released: never hold it while calling sendToTarget (deadlock risk)

        bool limit = price > 0;
        FIX44::NewOrderSingle order(
            FIX::ClOrdID(id),
            FIX::Side(side),
            FIX::TransactTime(),
            FIX::OrdType(limit ? FIX::OrdType_LIMIT : FIX::OrdType_MARKET));
        order.set(FIX::Symbol(sym));
        order.set(FIX::OrderQty(qty));
        log_.write("ORDER", "", id + " " + sym + " qty=" + num(qty)); // std::to_string(qty));
        if (limit) {
            order.set(FIX::Price(price));
            order.set(FIX::TimeInForce(FIX::TimeInForce_DAY));
        }

        // sendToTarget can throw (SessionNotFound) or return false.
        // A failed send must never look like a success.
        try {
            if (!FIX::Session::sendToTarget(order, sid))
                throw std::runtime_error("sendToTarget returned false");
            std::cout << "Sent order " << id << "\n";
        }
        catch (const FIX::SessionNotFound&) {
            markFailed(id, "session not found");
        }
        catch (const std::exception& e) {
            markFailed(id, e.what());
        }
    }

    void cancelOrder(const std::string& origId) {
        Order o;
        FIX::SessionID sid;
        std::string newId;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (!loggedOn_) { std::cout << "Not logged on.\n"; return; }
            auto it = orders_.find(origId);
            if (it == orders_.end()) { std::cout << "Unknown order.\n"; return; }
            o = it->second;
            sid = sid_;
            newId = prefix_ + std::to_string(++counter_);
        }
        FIX44::OrderCancelRequest c(
            FIX::OrigClOrdID(origId),
            FIX::ClOrdID(newId),
            FIX::Side(o.side),
            FIX::TransactTime());
        c.set(FIX::Symbol(o.symbol));
        c.set(FIX::OrderQty(o.qty));
        try {
            if (!FIX::Session::sendToTarget(c, sid))
                throw std::runtime_error("sendToTarget returned false");
            std::cout << "Sent cancel " << newId << " for " << origId << "\n";
        }
        catch (const std::exception& e) {
            std::cout << "Cancel send FAILED for " << origId << ": " << e.what() << "\n";
        }
    }

    void listOrders() {
        std::lock_guard<std::mutex> lk(mtx_);
        if (orders_.empty()) { std::cout << "No orders.\n"; return; }
        for (auto& [id, o] : orders_)
            std::cout << id << "  " << (o.side == '1' ? "BUY " : "SELL") << " " << o.symbol
            << " qty=" << o.qty << " px=" << o.price
            << " cum=" << o.cumQty << "  " << o.status << "\n";
    }
};

static void help() {
    std::cout << "Commands:\n"
        "  buy  SYMBOL QTY [PRICE]   (no price = market order)\n"
        "  sell SYMBOL QTY [PRICE]\n"
        "  cancel CLORDID\n"
        "  orders\n"
        "  help\n"
        "  quit\n";
}

int main(int argc, char** argv) {
    try {
        FIX::SessionSettings settings(argc > 1 ? argv[1] : "initiator.cfg");
        const FIX::Dictionary& defaults = settings.get();   // the [DEFAULT] section
        std::string appLog = defaults.has("AppLogFile")
            ? defaults.getString("AppLogFile") : "app_initiator.log";
        ClientApp app(settings, appLog);         // app needs the settings

        //ClientApp app(settings);                    
        FIX::FileStoreFactory store(settings);
        FIX::FileLogFactory log(settings);
        FIX::SocketInitiator initiator(app, store, settings, log);
        initiator.start();
        help();

        std::string line;
        while (std::cout << "> " << std::flush, std::getline(std::cin, line)) {
            std::istringstream in(line);
            std::string cmd;
            in >> cmd;
            if (cmd == "buy" || cmd == "sell") {
                std::string sym;
                double qty = 0, px = 0;
                in >> sym >> qty;
                in >> px;
                if (sym.empty() || qty <= 0) { std::cout << "Usage: buy SYMBOL QTY [PRICE]\n"; continue; }
                app.sendOrder(cmd == "buy" ? '1' : '2', sym, qty, px);
            }
            else if (cmd == "cancel") {
                std::string id;
                in >> id;
                if (id.empty()) { std::cout << "Usage: cancel CLORDID\n"; continue; }
                app.cancelOrder(id);
            }
            else if (cmd == "orders") {
                app.listOrders();
            }
            else if (cmd == "help") {
                help();
            }
            else if (cmd == "quit") {
                break;
            }
            else if (!cmd.empty()) {
                std::cout << "Unknown command. Type help.\n";
            }
        }
        initiator.stop();
    }
    catch (std::exception& e) {
        // Startup problems (bad config, cannot open store) end up here.
        std::cerr << e.what() << "\n";
        return 1;
    }
}