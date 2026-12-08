// ============================================================================
// acceptor.cpp  -  Week 2, stage 4: duplicates and out-of-order reports
//
// New in stage 4:
//   * a NewOrderSingle whose ClOrdID was ALREADY used is rejected
//     (150=8, 39=8, 103=6 duplicate order). Every id ever seen counts, also old
//     ids from a replace and the ids of cancel requests.
//   * three test symbols that make the exchange misbehave on purpose:
//       DUPFILL    the fill is sent twice with the SAME ExecID
//       FILLFIRST  the fill is sent BEFORE the ack, the ack arrives late
//       BADCUM     a stale report with a LOWER CumQty follows a partial fill
//
// From stage 3:
//   * cancel  (35=F)  -> ExecutionReport Canceled (150=4, 39=4), or an
//                        OrderCancelReject (35=9) when the order is unknown or
//                        already finished ("too late to cancel")
//   * replace (35=G)  -> ExecutionReport Replaced (150=5) with the NEW ClOrdID in
//                        tag 11 and the old one in tag 41, or an OrderCancelReject
//   * orders are kept by the exchange's OrderID (stable), with a map from every
//     live ClOrdID to it, so a replace can change the client's id
//
// Test symbols (type them in the initiator):
//   PART    two fills: 40% after 1 s, the rest after 2 s     buy PART 100 10
//   PARTSLOW 40% after 1 s, the rest only after 40 s: time to replace or
//           cancel a PARTLY FILLED order                      buy PARTSLOW 100 10
//   SLOW    one full fill after 5 s                          buy SLOW 100 10
//   NOFILL  ack only, the order stays New                    buy NOFILL 100 10
//   CXLRACE fills after 8 s, but cancels are answered after 10 s
//           -> a cancel sent within a few seconds LOSES the race: the fill arrives first
//              and the cancel is refused as "too late"       buy CXLRACE 100 10
//   REJ     rejected: 150=8, 39=8, 103=1                     buy REJ 10 5
//   FAIL    simulated crash, answered with a reject          buy FAIL 10 5
//   other   ack, then one full fill after 100 ms
//
// Test commands in the initiator for stage 4:  dup last   (sends the last order again)
// ============================================================================

#include "quickfix/Application.h"
#include "quickfix/MessageCracker.h"
#include "quickfix/FileStore.h"
#include "quickfix/FileLog.h"
#include "quickfix/SocketAcceptor.h"
#include "quickfix/SessionSettings.h"
#include "quickfix/fix44/NewOrderSingle.h"
#include "quickfix/fix44/OrderCancelRequest.h"
#include "quickfix/fix44/OrderCancelReplaceRequest.h"
#include "quickfix/fix44/OrderCancelReject.h"
#include "quickfix/fix44/ExecutionReport.h"
#include "EventLog.h"
#include "Scheduler.h"
#include <atomic>
#include <cmath>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

static std::string num(double v) {
    std::ostringstream o;
    o << std::setprecision(15) << v;
    return o.str();
}

// Price used for market orders. Unknown symbols get 100.
static double marketPrice(const std::string& sym) {
    static const std::map<std::string, double> table = {
        {"AAPL", 150.0}, {"MSFT", 300.0}, {"GOOG", 140.0}, {"TSLA", 200.0} };
    auto it = table.find(sym);
    return it != table.end() ? it->second : 100.0;
}

// tag 39 value -> word, for messages
static const char* statusName(char st) {
    switch (st) {
    case '0': return "New";
    case '1': return "PartiallyFilled";
    case '2': return "Filled";
    case '4': return "Canceled";
    case '8': return "Rejected";
    default:  return "?";
    }
}

// One fill step: when (ms after the ack) and what share of the ORIGINAL quantity.
struct Step { int delayMs; double fraction; };

static std::vector<Step> planFor(const std::string& sym) {
    if (sym == "PART")    return { {1000, 0.4}, {2000, 0.6} };
    if (sym == "PARTSLOW") return { {1000, 0.4}, {40000, 0.6} };
    if (sym == "SLOW")    return { {5000, 1.0} };
    if (sym == "CXLRACE") return { {8000, 1.0} };
    if (sym == "BADCUM")  return { {100, 0.6}, {3000, 0.4} };
    if (sym == "NOFILL")  return {};
    return { {100, 1.0} };
}

class ExecApp : public FIX::Application, public FIX::MessageCracker {
    // The exchange's own record of an order.
    struct AOrder {
        std::string clOrdId, symbol, orderId;   // clOrdId = the client's CURRENT id
        char   side = '1';
        double qty = 0, price = 0;              // price 0 = market order
        double cum = 0, leaves = 0, notional = 0;
        char   status = '0';                    // tag 39: '0' New, '1' Partial, '2' Filled, '4' Canceled, '8' Rejected
    };

    const FIX::SessionSettings& settings_;
    EventLog log_;
    std::mutex m_;                                   // protects orders_ and byClOrd_
    std::map<std::string, AOrder> orders_;           // key = OrderID (never changes)
    std::map<std::string, std::string> byClOrd_;     // current ClOrdID -> OrderID
    std::set<std::string> usedIds_;                  // every ClOrdID EVER seen (duplicate check)
    std::atomic<long long> seq_{ 0 };                  // for OrderID and ExecID
    std::string run_ = std::to_string(std::time(nullptr));
    Scheduler scheduler_;                            // declared LAST: its thread uses the members above

    // Build an ExecutionReport from the order's current numbers.
    FIX44::ExecutionReport makeReport(const AOrder& o, char execType, char ordStatus,
        double lastQty, double lastPx,
        const std::string& text, int rejReason = -1) {
        long long n = ++seq_;
        FIX44::ExecutionReport er(
            FIX::OrderID(o.orderId),                                   // 37
            FIX::ExecID("E" + run_ + "_" + std::to_string(n)),         // 17, unique
            FIX::ExecType(execType),                                   // 150
            FIX::OrdStatus(ordStatus),                                 // 39
            FIX::Side(o.side),                                         // 54
            FIX::LeavesQty(o.leaves),                                  // 151
            FIX::CumQty(o.cum),                                        // 14
            FIX::AvgPx(o.cum > 0 ? o.notional / o.cum : 0.0));         // 6
        er.set(FIX::ClOrdID(o.clOrdId));
        er.set(FIX::Symbol(o.symbol));
        er.set(FIX::OrderQty(o.qty));
        if (execType == 'F') {                                         // a trade
            er.set(FIX::LastQty(lastQty));                             // 32
            er.set(FIX::LastPx(lastPx));                               // 31
        }
        if (!text.empty()) er.set(FIX::Text(text));                    // 58
        if (rejReason >= 0) er.set(FIX::OrdRejReason(rejReason));      // 103
        return er;
    }

    // Send, but never throw: a failed send is logged, not fatal.
    void sendMsg(FIX::Message& msg, const FIX::SessionID& sid, const std::string& what) {
        try {
            if (!FIX::Session::sendToTarget(msg, sid))
                throw std::runtime_error("sendToTarget returned false");
        }
        catch (const std::exception& e) {
            std::cerr << what << " not sent: " << e.what() << "\n";
            log_.write("ERROR", sid.toString(), what + " not sent: " + e.what());
        }
    }

    // OrderCancelReject (35=9). responseTo: '1' = to a cancel, '2' = to a replace.
    // reason (tag 102): 0 too late, 1 unknown order, 6 duplicate ClOrdID, 99 other.
    void sendCancelReject(const FIX::SessionID& sid, const std::string& orderId, char ordStatus,
        const std::string& clOrdId, const std::string& origClOrdId,
        char responseTo, int reason, const std::string& why) {
        FIX::OrderID fOid(orderId);
        FIX::ClOrdID fCl(clOrdId);
        FIX::OrigClOrdID fOrig(origClOrdId);
        FIX::OrdStatus fSt(ordStatus);
        FIX::CxlRejResponseTo fTo(responseTo);
        FIX44::OrderCancelReject rej(fOid, fCl, fOrig, fSt, fTo);
        rej.set(FIX::CxlRejReason(reason));            // 102
        rej.set(FIX::Text(why));                       // 58
        sendMsg(rej, sid, "cancel reject for " + origClOrdId);
        log_.write("STATE", sid.toString(), origClOrdId + " cancel/replace refused: " + why);
    }

    // Apply one fill step to the order, under the lock. Returns false if there is
    // nothing to fill (order unknown or already finished, e.g. canceled meanwhile).
    bool applyFill(const std::string& orderId, double fraction, bool last,
        AOrder& snap, double& lastQty, double& lastPx) {
        std::lock_guard<std::mutex> lk(m_);
        auto it = orders_.find(orderId);
        if (it == orders_.end()) return false;
        AOrder& o = it->second;
        if (o.status != '0' && o.status != '1') return false;
        double want = std::round(fraction * o.qty);
        lastQty = last ? o.leaves : (want < o.leaves ? want : o.leaves);
        if (lastQty <= 0) return false;
        lastPx = o.price > 0 ? o.price : marketPrice(o.symbol);
        o.cum += lastQty;
        o.leaves -= lastQty;
        o.notional += lastQty * lastPx;
        o.status = o.leaves > 1e-9 ? '1' : '2';
        snap = o;                                   // copy for use unlocked
        return true;
    }

    // Runs on the worker thread: apply one fill step and send the report.
    void doFill(const FIX::SessionID& sid, const std::string& orderId, double fraction, bool last) {
        AOrder snap;
        double lastQty = 0, lastPx = 0;
        if (!applyFill(orderId, fraction, last, snap, lastQty, lastPx)) return;
        // (the mutex is released here, BEFORE sending: deadlock rule)

        FIX44::ExecutionReport er = makeReport(snap, 'F', snap.status, lastQty, lastPx, "");
        FIX44::ExecutionReport again = er;          // copy BEFORE sending: same ExecID, for DUPFILL
        sendMsg(er, sid, snap.clOrdId + " fill");
        log_.write("STATE", sid.toString(),
            snap.clOrdId + " -> " + statusName(snap.status) +
            " last=" + num(lastQty) + "@" + num(lastPx) +
            " cum=" + num(snap.cum) + " leaves=" + num(snap.leaves));

        if (snap.symbol == "DUPFILL") {             // test hook: the very same report again
            sendMsg(again, sid, snap.clOrdId + " fill (duplicate)");
            log_.write("EVENT", sid.toString(), snap.clOrdId + " sent the same fill twice (DUPFILL hook)");
        }
        if (snap.symbol == "BADCUM" && snap.status == '1') {   // test hook: a STALE report
            AOrder bad = snap;
            bad.cum = snap.cum - 20;
            bad.leaves = snap.leaves + 20;
            bad.notional = bad.cum * lastPx;
            FIX44::ExecutionReport stale = makeReport(bad, 'F', '1', 20, lastPx, "stale report (BADCUM hook)");
            sendMsg(stale, sid, snap.clOrdId + " stale report");
            log_.write("EVENT", sid.toString(), snap.clOrdId + " sent a stale report with lower CumQty (BADCUM hook)");
        }
    }

    // Runs on the worker thread: decide about a cancel request at THIS moment.
    void processCancel(const FIX::SessionID& sid, const std::string& cancelId, const std::string& origId) {
        bool accepted = false, known = false;
        AOrder snap;
        {
            std::lock_guard<std::mutex> lk(m_);
            auto bi = byClOrd_.find(origId);
            if (bi != byClOrd_.end()) {
                known = true;
                AOrder& o = orders_[bi->second];
                if (o.status == '0' || o.status == '1') {
                    o.status = '4';
                    o.leaves = 0;
                    accepted = true;
                }
                snap = o;
            }
        }
        if (accepted) {
            FIX44::ExecutionReport er = makeReport(snap, '4', '4', 0, 0, "");
            er.set(FIX::ClOrdID(cancelId));            // tag 11: the id of the cancel request
            er.set(FIX::OrigClOrdID(origId));          // tag 41: the order that was canceled
            sendMsg(er, sid, origId + " cancel ack");
            log_.write("STATE", sid.toString(), origId + " -> Canceled cum=" + num(snap.cum));
        }
        else if (!known) {
            sendCancelReject(sid, "NONE", '8', cancelId, origId, '1', 1, "unknown order");
        }
        else {
            sendCancelReject(sid, snap.orderId, snap.status, cancelId, origId, '1', 0,
                std::string("too late to cancel (order is ") + statusName(snap.status) + ")");
        }
    }

public:
    ExecApp(const FIX::SessionSettings& s, const std::string& logPath)
        : settings_(s), log_(logPath) {
    }

    // ------------------------------------------------------------------
    // FIX::Application callbacks
    // ------------------------------------------------------------------
    void onCreate(const FIX::SessionID&) override {}

    void onLogon(const FIX::SessionID& s) override {
        log_.write("EVENT", s.toString(), "logon");
        std::cout << "Logon: " << s << "\n";
    }

    void onLogout(const FIX::SessionID& s) override {
        log_.write("EVENT", s.toString(), "logout");
        std::cout << "Logout: " << s << "\n";
    }

    void toAdmin(FIX::Message& m, const FIX::SessionID& sid) override {
        log_.write("OUT-ADM", sid.toString(), EventLog::summary(m));
    }

    void fromAdmin(const FIX::Message& message, const FIX::SessionID& sid) override {
        log_.write("IN-ADM", sid.toString(), EventLog::summary(message));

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
            log_.write("EVENT", sid.toString(), "logon REJECTED: bad credentials");
            std::cout << "Rejecting logon from " << sid << " (bad credentials)\n";
            throw FIX::RejectLogon("Invalid username or password");
        }
    }

    void toApp(FIX::Message& m, const FIX::SessionID& sid) override {
        log_.write("OUT", sid.toString(), EventLog::summary(m));
    }

    void fromApp(const FIX::Message& m, const FIX::SessionID& sid) override {
        log_.write("IN", sid.toString(), EventLog::summary(m));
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

        AOrder ord;
        ord.clOrdId = clOrdID.getValue();
        ord.symbol = symbol.getValue();
        ord.side = side.getValue();
        ord.qty = qty.getValue();
        ord.price = price.getValue();
        ord.leaves = ord.qty;
        ord.orderId = "O" + run_ + "_" + std::to_string(++seq_);

        try {
            if (ord.symbol == "FAIL")
                throw std::runtime_error("simulated failure (test hook)");

            if (ord.symbol == "REJ") {                  // business reject: unknown symbol
                ord.leaves = 0;
                ord.status = '8';
                FIX44::ExecutionReport rej = makeReport(ord, '8', '8', 0, 0,
                    "symbol not tradable (test hook)", 1);
                sendMsg(rej, s, ord.clOrdId + " reject");
                log_.write("STATE", s.toString(), ord.clOrdId + " -> Rejected (REJ)");
                return;
            }

            // Duplicate check and "remember the order" in ONE locked step, so two
            // orders with the same id can never both get in.
            bool duplicate = false;
            {
                std::lock_guard<std::mutex> lk(m_);
                if (usedIds_.count(ord.clOrdId)) {
                    duplicate = true;
                }
                else {
                    usedIds_.insert(ord.clOrdId);
                    orders_[ord.orderId] = ord;
                    byClOrd_[ord.clOrdId] = ord.orderId;
                }
            }
            if (duplicate) {
                // NOTE: this reject carries the SAME ClOrdID as the order that is
                // already live. An OMS must not mark that live order as rejected.
                ord.leaves = 0;
                ord.status = '8';
                FIX44::ExecutionReport rej = makeReport(ord, '8', '8', 0, 0,
                    "duplicate ClOrdID " + ord.clOrdId, 6);
                sendMsg(rej, s, ord.clOrdId + " duplicate reject");
                log_.write("ERROR", s.toString(), ord.clOrdId + " rejected: duplicate ClOrdID");
                return;
            }

            if (ord.symbol == "FILLFIRST") {            // test hook: the fill overtakes the ack
                // The ack describes the order as it was, so it is built BEFORE the fill ...
                FIX44::ExecutionReport lateAck = makeReport(ord, '0', '0', 0, 0, "");
                AOrder snap;
                double lastQty = 0, lastPx = 0;
                if (applyFill(ord.orderId, 1.0, true, snap, lastQty, lastPx)) {
                    FIX44::ExecutionReport fill = makeReport(snap, 'F', snap.status, lastQty, lastPx, "");
                    sendMsg(fill, s, ord.clOrdId + " fill");          // ... but the FILL goes out first
                    sendMsg(lateAck, s, ord.clOrdId + " late ack");   // and the ack second
                    log_.write("STATE", s.toString(), ord.clOrdId + " -> Filled, then late ack (FILLFIRST hook)");
                }
                return;
            }

            // 1. The ack, sent right here on the QuickFIX thread
            FIX44::ExecutionReport ack = makeReport(ord, '0', '0', 0, 0, "");
            sendMsg(ack, s, ord.clOrdId + " ack");
            log_.write("STATE", s.toString(), ord.clOrdId + " -> New");

            // 2. The fills, scheduled for later. They are queued AFTER the ack
            //    was handed to the session, so they cannot overtake it.
            std::vector<Step> steps = planFor(ord.symbol);
            for (size_t i = 0; i < steps.size(); ++i) {
                bool last = (i + 1 == steps.size());
                std::string oid = ord.orderId;
                double frac = steps[i].fraction;
                scheduler_.schedule(steps[i].delayMs,
                    [this, s, oid, frac, last] { doFill(s, oid, frac, last); });
            }
        }
        catch (const std::exception& e) {
            std::cerr << "Order " << ord.clOrdId << " failed: " << e.what() << "\n";
            log_.write("ERROR", s.toString(), ord.clOrdId + " " + e.what());
            ord.leaves = 0;
            FIX44::ExecutionReport rej = makeReport(ord, '8', '8', 0, 0, e.what());
            sendMsg(rej, s, ord.clOrdId + " reject");
        }
    }

    // ------------------------------------------------------------------
    // 35=F OrderCancelRequest: decided later, on the worker thread, so that a
    // fill and a cancel can genuinely cross (symbol CXLRACE delays the answer).
    // ------------------------------------------------------------------
    void onMessage(const FIX44::OrderCancelRequest& c, const FIX::SessionID& s) override {
        FIX::OrigClOrdID orig;
        FIX::ClOrdID cl;
        c.get(orig);
        c.get(cl);
        std::string origId = orig.getValue();
        std::string clId = cl.getValue();

        int delayMs = 0;
        {
            std::lock_guard<std::mutex> lk(m_);
            usedIds_.insert(clId);                      // the cancel request's own id is used too
            auto bi = byClOrd_.find(origId);
            if (bi != byClOrd_.end() && orders_[bi->second].symbol == "CXLRACE") delayMs = 10000;
        }
        scheduler_.schedule(delayMs, [this, s, clId, origId] { processCancel(s, clId, origId); });
    }

    // ------------------------------------------------------------------
    // 35=G OrderCancelReplaceRequest: change quantity and/or price. If accepted
    // the order keeps its OrderID but gets the NEW ClOrdID.
    // ------------------------------------------------------------------
    void onMessage(const FIX44::OrderCancelReplaceRequest& r, const FIX::SessionID& s) override {
        FIX::OrigClOrdID orig;
        FIX::ClOrdID cl;
        FIX::OrderQty qty;
        FIX::Price price(0);
        r.get(orig);
        r.get(cl);
        r.get(qty);
        if (r.isSetField(FIX::FIELD::Price)) r.get(price);
        std::string origId = orig.getValue();
        std::string newId = cl.getValue();

        bool accepted = false, known = false;
        int reason = 1;
        std::string why = "unknown order";
        AOrder snap;
        {
            std::lock_guard<std::mutex> lk(m_);
            auto bi = byClOrd_.find(origId);
            if (bi != byClOrd_.end()) {
                known = true;
                std::string oid = bi->second;           // copy: the iterator dies on erase
                AOrder& o = orders_[oid];
                snap = o;
                if (o.status != '0' && o.status != '1') {
                    reason = 0;
                    why = std::string("too late to replace (order is ") + statusName(o.status) + ")";
                }
                else if (qty.getValue() <= o.cum) {
                    reason = 99;
                    why = "new quantity must be above the filled quantity";
                }
                else if (usedIds_.count(newId)) {
                    reason = 6;
                    why = "duplicate ClOrdID";
                }
                else {
                    byClOrd_.erase(origId);             // the old id stops being valid ...
                    usedIds_.insert(newId);             // ... but stays "used" for ever
                    byClOrd_[newId] = oid;
                    o.clOrdId = newId;
                    o.qty = qty.getValue();
                    o.leaves = o.qty - o.cum;
                    if (price.getValue() > 0) o.price = price.getValue();
                    snap = o;
                    accepted = true;
                }
            }
        }
        if (accepted) {
            FIX44::ExecutionReport er = makeReport(snap, '5', snap.status, 0, 0, "");
            er.set(FIX::OrigClOrdID(origId));           // tag 41: the id it replaced
            if (snap.price > 0) er.set(FIX::Price(snap.price));
            sendMsg(er, s, origId + " replace ack");
            log_.write("STATE", s.toString(), origId + " -> replaced by " + newId + " qty=" +
                num(snap.qty) + " px=" + num(snap.price) + " (" +
                statusName(snap.status) + ")");
        }
        else {
            sendCancelReject(s, known ? snap.orderId : "NONE", known ? snap.status : '8',
                newId, origId, '2', reason, why);
        }
    }
};

int main(int argc, char** argv) {
    try {
        FIX::SessionSettings settings(argc > 1 ? argv[1] : "acceptor.cfg");
        const FIX::Dictionary& defaults = settings.get();
        std::string appLog = defaults.has("AppLogFile")
            ? defaults.getString("AppLogFile") : "app_acceptor.log";
        ExecApp app(settings, appLog);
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