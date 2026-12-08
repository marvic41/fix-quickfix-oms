// ============================================================================
// initiator.cpp  -  Week 2, stage 1
//   * orders live in the Order state machine (Order.h)
//   * every ExecutionReport is applied as an event: legal moves are accepted,
//     duplicates and illegal events are refused and logged
//   * Day 3 credentials, Day 5 event log, Day 6 configurable log file
//
// Config ([SESSION]): Username=..., Password=...
// Config ([DEFAULT], optional): AppLogFile=app_initiator.log
// ============================================================================

#include "quickfix/Application.h"
#include "quickfix/MessageCracker.h"
#include "quickfix/FileStore.h"
#include "quickfix/FileLog.h"
#include "quickfix/SocketInitiator.h"
#include "quickfix/SessionSettings.h"
#include "quickfix/fix44/NewOrderSingle.h"
#include "quickfix/fix44/OrderCancelRequest.h"
#include "quickfix/fix44/OrderCancelReplaceRequest.h"
#include "quickfix/fix44/ExecutionReport.h"
#include "quickfix/fix44/OrderCancelReject.h"
#include "quickfix/fix44/BusinessMessageReject.h"
#include "EventLog.h"
#include "Order.h"
#include <algorithm>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>

static std::string pretty(std::string s) {
    std::replace(s.begin(), s.end(), '\x01', '|');
    return s;
}

// Number to text without trailing zeros (100, 150.5)
static std::string num(double v) {
    std::ostringstream o;
    o << std::setprecision(15) << v;
    return o.str();
}

class ClientApp : public FIX::Application, public FIX::MessageCracker {
    // ---- shared between the main thread and QuickFIX threads: guarded by mtx_ ----
    std::mutex mtx_;
    FIX::SessionID sid_;
    bool loggedOn_ = false;
    std::map<std::string, Order> orders_;     // key = ClOrdID of the ORIGINAL order
    std::map<std::string, std::string> alias_;  // every ClOrdID ever used -> key in orders_
    std::string lastKey_;                       // the most recent order: the word "last" in commands
    long long counter_ = 0;
    std::string prefix_ = "ORD" + std::to_string(std::time(nullptr)) + "_";

    // ---- fixed after construction ----
    const FIX::SessionSettings& settings_;
    EventLog log_;

    // Find our order from the ids found in a message (tag 41 first, then tag 11).
    // The caller must hold mtx_. Returns "" if the order is unknown.
    std::string resolveKey(const std::string& a, const std::string& b) {
        auto i = alias_.find(a);
        if (!a.empty() && i != alias_.end()) return i->second;
        auto j = alias_.find(b);
        if (!b.empty() && j != alias_.end()) return j->second;
        return "";
    }

    void markFailed(const std::string& id, const std::string& why) {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            auto it = orders_.find(id);
            if (it != orders_.end()) it->second.sendFailed = true;
        }
        log_.write("ERROR", "", id + " send failed: " + why);
        std::cout << "Send FAILED for " << id << ": " << why << "\n";
    }

public:
    ClientApp(const FIX::SessionSettings& s, const std::string& logPath)
        : settings_(s), log_(logPath) {
    }

    // ------------------------------------------------------------------
    // FIX::Application callbacks
    // ------------------------------------------------------------------
    void onCreate(const FIX::SessionID&) override {}

    void onLogon(const FIX::SessionID& s) override {
        log_.write("EVENT", s.toString(), "logon");
        std::lock_guard<std::mutex> lk(mtx_);
        sid_ = s;
        loggedOn_ = true;
        std::cout << "\n[Logon] " << s << "\n> " << std::flush;
    }

    void onLogout(const FIX::SessionID& s) override {
        log_.write("EVENT", s.toString(), "logout");
        std::lock_guard<std::mutex> lk(mtx_);
        loggedOn_ = false;
        std::cout << "\n[Logout] " << s << "\n> " << std::flush;
    }

    void toAdmin(FIX::Message& message, const FIX::SessionID& sid) override {
        log_.write("OUT-ADM", sid.toString(), EventLog::summary(message));
        FIX::MsgType msgType;
        message.getHeader().getField(msgType);
        if (msgType.getValue() == FIX::MsgType_Logon) {
            const FIX::Dictionary& d = settings_.get(sid);
            if (d.has("Username")) message.setField(FIX::Username(d.getString("Username")));
            if (d.has("Password")) message.setField(FIX::Password(d.getString("Password")));
        }
    }

    void fromAdmin(const FIX::Message& m, const FIX::SessionID& sid) override {
        log_.write("IN-ADM", sid.toString(), EventLog::summary(m));
    }

    void toApp(FIX::Message& m, const FIX::SessionID& sid) override {
        log_.write("OUT", sid.toString(), EventLog::summary(m));
    }

    void fromApp(const FIX::Message& m, const FIX::SessionID& sid) override {
        log_.write("IN", sid.toString(), EventLog::summary(m));
        crack(m, sid);
    }

    // ------------------------------------------------------------------
    // 35=8 ExecutionReport: turn it into an event and apply it to the order
    // ------------------------------------------------------------------
    void onMessage(const FIX44::ExecutionReport& er, const FIX::SessionID& sid) override {
        FIX::ClOrdID cl;
        FIX::OrdStatus st;
        FIX::ExecID ex;
        FIX::ExecType et;
        er.get(cl);
        er.get(st);
        er.get(ex);
        er.get(et);

        // After a cancel or replace, tag 11 holds the NEW ClOrdID and tag 41 the
        // one it refers to. We look the order up through alias_ with either.
        std::string orig = er.isSetField(FIX::FIELD::OrigClOrdID)
            ? er.getField(FIX::FIELD::OrigClOrdID) : "";

        ExecEvent ev;
        ev.execId = ex.getValue();
        ev.ordStatus = st.getValue();
        ev.execType = et.getValue();
        if (er.isSetField(FIX::FIELD::CumQty)) { FIX::CumQty q;    er.get(q); ev.cumQty = q.getValue(); }
        if (er.isSetField(FIX::FIELD::LeavesQty)) { FIX::LeavesQty q; er.get(q); ev.leavesQty = q.getValue(); }
        if (er.isSetField(FIX::FIELD::OrderQty)) { FIX::OrderQty q;  er.get(q); ev.orderQty = q.getValue(); }
        if (er.isSetField(FIX::FIELD::Price)) { FIX::Price q;     er.get(q); ev.price = q.getValue(); }

        std::string key;
        bool found = false;
        ApplyResult res = ApplyResult::Applied;
        std::string state, problem;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            key = resolveKey(orig, cl.getValue());
            auto it = orders_.find(key);
            if (!key.empty() && it != orders_.end()) {
                found = true;
                res = it->second.apply(ev);
                if (res == ApplyResult::Applied && ev.execType == '5')
                    it->second.curClOrdId = cl.getValue();      // the replace changed the live id
                state = toText(it->second.state);
                problem = it->second.lastProblem;
            }
        }

        // The venue's own explanation (58 Text, 103 OrdRejReason), if it gave one
        std::string extra;
        if (er.isSetField(FIX::FIELD::OrdRejReason)) extra += " 103=" + er.getField(FIX::FIELD::OrdRejReason);
        if (er.isSetField(FIX::FIELD::Text))         extra += " 58=" + er.getField(FIX::FIELD::Text);

        std::string tag = "STATE";
        std::string text = key + " -> " + state + " cum=" + num(ev.cumQty) + " leaves=" + num(ev.leavesQty);
        if (!found) {
            tag = "ERROR";
            text = "ExecutionReport for unknown order " + (orig.empty() ? cl.getValue() : orig);
        }
        else if (res == ApplyResult::Duplicate) {
            tag = "WARN";
            text = key + " duplicate ExecID " + ev.execId + " ignored";
        }
        else if (res != ApplyResult::Applied) {
            tag = "ERROR";
            text = key + " event refused: " + problem + " (state stays " + state + ")" + extra;
        }
        log_.write(tag, sid.toString(), text);
        std::cout << "\n[" << tag << "] " << text << "\n  " << pretty(er.toString()) << "\n> " << std::flush;
    }

    // 35=9 OrderCancelReject: the venue refused our cancel or replace.
    // The order goes back to the state it had before we asked, unless it has
    // already moved on (for example it was filled while the request was in flight).
    void onMessage(const FIX44::OrderCancelReject& r, const FIX::SessionID& sid) override {
        FIX::ClOrdID cl;
        FIX::OrigClOrdID orig;
        FIX::CxlRejResponseTo to;
        r.get(cl);
        r.get(orig);
        r.get(to);
        std::string why = r.isSetField(FIX::FIELD::Text) ? r.getField(FIX::FIELD::Text) : "";
        std::string code = r.isSetField(FIX::FIELD::CxlRejReason) ? r.getField(FIX::FIELD::CxlRejReason) : "?";

        std::string key, state;
        bool known = false, reverted = false;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            key = resolveKey(orig.getValue(), cl.getValue());
            auto it = orders_.find(key);
            if (!key.empty() && it != orders_.end()) {
                known = true;
                reverted = it->second.onCancelReject();
                state = toText(it->second.state);
            }
        }
        std::string text = known
            ? std::string(to.getValue() == '2' ? "replace" : "cancel") + " of " + key +
            " refused (102=" + code + ", " + why + "); " +
            (reverted ? "back to " : "state stays ") + state
            : "OrderCancelReject for unknown order " + orig.getValue();
        log_.write(known ? "STATE" : "ERROR", sid.toString(), text);
        std::cout << "\n[CancelReject] " << text << "\n  " << pretty(r.toString()) << "\n> " << std::flush;
    }

    void onMessage(const FIX44::BusinessMessageReject& r, const FIX::SessionID& sid) override {
        log_.write("IN", sid.toString(), "BusinessMessageReject");
        std::cout << "\n[BusinessReject] " << pretty(r.toString()) << "\n> " << std::flush;
    }

    // ------------------------------------------------------------------
    // Commands from the console (main thread)
    // ------------------------------------------------------------------
    void sendOrder(char side, const std::string& sym, double qty, double price) {
        std::string id;
        FIX::SessionID sid;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (!loggedOn_) { std::cout << "Not logged on.\n"; return; }
            id = prefix_ + std::to_string(++counter_);
            sid = sid_;
            Order o;                       // starts as PendingNew
            o.clOrdId = id; o.curClOrdId = id; o.symbol = sym; o.side = side;
            o.qty = qty; o.price = price; o.leavesQty = qty;
            orders_[id] = o;
            alias_[id] = id;
            lastKey_ = id;
        }
        log_.write("ORDER", "", id + " " + sym + " qty=" + num(qty));

        bool limit = price > 0;
        FIX44::NewOrderSingle order(
            FIX::ClOrdID(id),
            FIX::Side(side),
            FIX::TransactTime(),
            FIX::OrdType(limit ? FIX::OrdType_LIMIT : FIX::OrdType_MARKET));
        order.set(FIX::Symbol(sym));
        order.set(FIX::OrderQty(qty));
        if (limit) {
            order.set(FIX::Price(price));
            order.set(FIX::TimeInForce(FIX::TimeInForce_DAY));
        }
        try {
            if (!FIX::Session::sendToTarget(order, sid))
                throw std::runtime_error("sendToTarget returned false");
            std::cout << "Sent order " << id << "\n";
        }
        catch (const std::exception& e) {
            markFailed(id, e.what());
        }
    }

    // Test command: send an order AGAIN with the same ClOrdID, as if a retry or a bug
    // sent it twice. Our own order store is not touched.
    void resendOrder(const std::string& id) {
        Order o;
        std::string key;
        FIX::SessionID sid;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (!loggedOn_) { std::cout << "Not logged on.\n"; return; }
            key = (id == "last") ? lastKey_ : resolveKey(id, "");
            auto it = orders_.find(key);
            if (key.empty() || it == orders_.end()) { std::cout << "Unknown order.\n"; return; }
            o = it->second;
            sid = sid_;
        }
        log_.write("ORDER", "", key + " sent AGAIN with the same ClOrdID (dup test)");
        bool limit = o.price > 0;
        FIX::ClOrdID fId(key);
        FIX::Side fSide(o.side);
        FIX::TransactTime fTime;
        FIX::OrdType fType(limit ? FIX::OrdType_LIMIT : FIX::OrdType_MARKET);
        FIX44::NewOrderSingle order(fId, fSide, fTime, fType);
        order.set(FIX::Symbol(o.symbol));
        order.set(FIX::OrderQty(o.qty));
        if (limit) {
            order.set(FIX::Price(o.price));
            order.set(FIX::TimeInForce(FIX::TimeInForce_DAY));
        }
        try {
            if (!FIX::Session::sendToTarget(order, sid))
                throw std::runtime_error("sendToTarget returned false");
            std::cout << "Sent order " << key << " AGAIN\n";
        }
        catch (const std::exception& e) {
            std::cout << "Send FAILED: " << e.what() << "\n";
        }
    }

    // Ask the venue to cancel an order. The order goes to PendingCancel NOW;
    // the answer (ExecutionReport 150=4, or OrderCancelReject) decides what comes next.
    void cancelOrder(const std::string& id) {
        std::string key, newId, orig, symbol;
        char side = '1';
        double qty = 0;
        FIX::SessionID sid;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (!loggedOn_) { std::cout << "Not logged on.\n"; return; }
            key = (id == "last") ? lastKey_ : resolveKey(id, "");
            auto it = orders_.find(key);
            if (key.empty() || it == orders_.end()) { std::cout << "Unknown order.\n"; return; }
            Order& o = it->second;
            if (!o.requestCancel()) {
                std::cout << "Cannot cancel " << key << " in state " << toText(o.state) << "\n";
                return;
            }
            newId = prefix_ + std::to_string(++counter_);
            alias_[newId] = key;
            orig = o.curClOrdId; symbol = o.symbol; side = o.side; qty = o.qty;
            sid = sid_;
        }
        log_.write("STATE", "", key + " -> PendingCancel (requested as " + newId + ")");

        // Named objects first: writing FIX::OrigClOrdID(orig) directly inside the
        // constructor call, with a local variable called orig, is parsed by C++ as a
        // function declaration (the "most vexing parse").
        FIX::OrigClOrdID fOrig(orig);
        FIX::ClOrdID fNew(newId);
        FIX::Side fSide(side);
        FIX::TransactTime fTime;
        FIX44::OrderCancelRequest c(fOrig, fNew, fSide, fTime);
        c.set(FIX::Symbol(symbol));
        c.set(FIX::OrderQty(qty));
        try {
            if (!FIX::Session::sendToTarget(c, sid))
                throw std::runtime_error("sendToTarget returned false");
            std::cout << "Sent cancel " << newId << " for " << orig << "\n";
        }
        catch (const std::exception& e) {
            {   // the request never left: undo the local PendingCancel
                std::lock_guard<std::mutex> lk(mtx_);
                orders_[key].onCancelReject();
            }
            log_.write("ERROR", "", key + " cancel send failed: " + e.what());
            std::cout << "Cancel send FAILED for " << key << ": " << e.what() << "\n";
        }
    }

    // Ask the venue to change quantity (and optionally price). newPrice 0 = keep the price.
    void replaceOrder(const std::string& id, double newQty, double newPrice) {
        std::string key, newId, orig, symbol;
        char side = '1';
        double price = 0;
        FIX::SessionID sid;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (!loggedOn_) { std::cout << "Not logged on.\n"; return; }
            key = (id == "last") ? lastKey_ : resolveKey(id, "");
            auto it = orders_.find(key);
            if (key.empty() || it == orders_.end()) { std::cout << "Unknown order.\n"; return; }
            Order& o = it->second;
            if (!o.requestReplace()) {
                std::cout << "Cannot replace " << key << " in state " << toText(o.state) << "\n";
                return;
            }
            newId = prefix_ + std::to_string(++counter_);
            alias_[newId] = key;
            orig = o.curClOrdId; symbol = o.symbol; side = o.side;
            price = newPrice > 0 ? newPrice : o.price;
            sid = sid_;
        }
        log_.write("STATE", "", key + " -> PendingReplace (requested as " + newId + " qty=" +
            num(newQty) + " px=" + num(price) + ")");

        bool limit = price > 0;
        FIX::OrigClOrdID fOrig(orig);
        FIX::ClOrdID fNew(newId);
        FIX::Side fSide(side);
        FIX::TransactTime fTime;
        FIX::OrdType fType(limit ? FIX::OrdType_LIMIT : FIX::OrdType_MARKET);
        FIX44::OrderCancelReplaceRequest r(fOrig, fNew, fSide, fTime, fType);
        r.set(FIX::Symbol(symbol));
        r.set(FIX::OrderQty(newQty));
        if (limit) r.set(FIX::Price(price));
        try {
            if (!FIX::Session::sendToTarget(r, sid))
                throw std::runtime_error("sendToTarget returned false");
            std::cout << "Sent replace " << newId << " for " << orig << "\n";
        }
        catch (const std::exception& e) {
            {
                std::lock_guard<std::mutex> lk(mtx_);
                orders_[key].onCancelReject();
            }
            log_.write("ERROR", "", key + " replace send failed: " + e.what());
            std::cout << "Replace send FAILED for " << key << ": " << e.what() << "\n";
        }
    }

    void listOrders() {
        std::lock_guard<std::mutex> lk(mtx_);
        if (orders_.empty()) { std::cout << "No orders.\n"; return; }
        for (auto& [id, o] : orders_)
            std::cout << id << (o.curClOrdId != id ? " (now " + o.curClOrdId + ")" : "")
            << "  " << (o.side == '1' ? "BUY " : "SELL") << " " << o.symbol
            << " qty=" << num(o.qty) << " px=" << num(o.price)
            << " cum=" << num(o.cumQty) << " leaves=" << num(o.leavesQty)
            << "  " << (o.sendFailed ? "SendFailed" : toText(o.state)) << "\n";
    }
};

static void help() {
    std::cout << "Commands:\n"
        "  buy  SYMBOL QTY [PRICE]   (no price = market order)\n"
        "  sell SYMBOL QTY [PRICE]\n"
        "  cancel CLORDID | last\n"
        "  replace CLORDID | last  NEWQTY [NEWPRICE]\n"
        "  dup last | CLORDID         (test: send an order again, same ClOrdID)\n"
        "  orders\n"
        "  help\n"
        "  quit\n";
}

int main(int argc, char** argv) {
    try {
        FIX::SessionSettings settings(argc > 1 ? argv[1] : "initiator.cfg");
        const FIX::Dictionary& defaults = settings.get();
        std::string appLog = defaults.has("AppLogFile")
            ? defaults.getString("AppLogFile") : "app_initiator.log";
        ClientApp app(settings, appLog);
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
            else if (cmd == "replace") {
                std::string id;
                double q = 0, px = 0;
                in >> id >> q;
                in >> px;                         // stays 0 if not typed = keep the price
                if (id.empty() || q <= 0) { std::cout << "Usage: replace CLORDID NEWQTY [NEWPRICE]\n"; continue; }
                app.replaceOrder(id, q, px);
            }
            else if (cmd == "dup") {
                std::string id;
                in >> id;
                if (id.empty()) id = "last";
                app.resendOrder(id);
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
        std::cerr << e.what() << "\n";
        return 1;
    }
}