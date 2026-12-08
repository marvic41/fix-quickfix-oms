#pragma once
// ============================================================================
// Order.h  -  Week 2, stage 1: the order state machine of the mini OMS
//
// No QuickFIX in this file on purpose: it can be unit-tested in milliseconds,
// and it compiles unchanged on Linux.
//
// Idea: every order has ONE state. An ExecutionReport is an EVENT that asks
// the order to move to a new state. The order accepts the event only if the
// move is legal and the numbers make sense. Otherwise it keeps its state and
// reports why, so the OMS can log it instead of silently trusting bad data.
//
//   PendingNew -> New -> PartiallyFilled -> Filled
//        |         |  \                 \-> Canceled / Expired
//        |         |   \-> PendingCancel / PendingReplace (we asked)
//        \-> Rejected
// ============================================================================

#include <set>
#include <string>

enum class OrdState {
    PendingNew, New, PartiallyFilled, Filled,
    PendingCancel, Canceled, PendingReplace, Replaced,
    Rejected, Expired, Unknown
};

inline const char* toText(OrdState s) {
    switch (s) {
    case OrdState::PendingNew:      return "PendingNew";
    case OrdState::New:             return "New";
    case OrdState::PartiallyFilled: return "PartiallyFilled";
    case OrdState::Filled:          return "Filled";
    case OrdState::PendingCancel:   return "PendingCancel";
    case OrdState::Canceled:        return "Canceled";
    case OrdState::PendingReplace:  return "PendingReplace";
    case OrdState::Replaced:        return "Replaced";
    case OrdState::Rejected:        return "Rejected";
    case OrdState::Expired:         return "Expired";
    default:                        return "Unknown";
    }
}

// FIX tag 39 (OrdStatus) value -> our state
inline OrdState fromOrdStatus(char c) {
    switch (c) {
    case 'A': return OrdState::PendingNew;
    case '0': return OrdState::New;
    case '1': return OrdState::PartiallyFilled;
    case '2': return OrdState::Filled;
    case '6': return OrdState::PendingCancel;
    case '4': return OrdState::Canceled;
    case 'E': return OrdState::PendingReplace;
    case '5': return OrdState::Replaced;
    case '8': return OrdState::Rejected;
    case 'C': return OrdState::Expired;
    default:  return OrdState::Unknown;
    }
}

// Final states: nothing more should ever happen to the order.
inline bool isTerminal(OrdState s) {
    return s == OrdState::Filled || s == OrdState::Canceled || s == OrdState::Rejected ||
        s == OrdState::Expired || s == OrdState::Replaced;
}

// The legal moves. Edit this table to change the rules of your OMS.
inline bool isLegalTransition(OrdState from, OrdState to) {
    using S = OrdState;
    switch (from) {
    case S::PendingNew:
        // A fill can arrive before the ack, so PendingNew -> fills is allowed.
        return to == S::PendingNew || to == S::New || to == S::PartiallyFilled ||
            to == S::Filled || to == S::Rejected || to == S::Canceled || to == S::Expired;
    case S::New:
    case S::PartiallyFilled:
        return to == S::PartiallyFilled || to == S::Filled || to == S::Canceled ||
            to == S::Expired || to == S::PendingCancel || to == S::PendingReplace ||
            to == S::Replaced;
    case S::PendingCancel:
        // A fill can still arrive while the cancel is pending.
        return to == S::PendingCancel || to == S::Canceled || to == S::Filled ||
            to == S::PartiallyFilled;
    case S::PendingReplace:
        return to == S::PendingReplace || to == S::Replaced || to == S::Filled ||
            to == S::PartiallyFilled || to == S::Canceled;
    default:
        return false;       // terminal states accept nothing
    }
}

// What an ExecutionReport tells us (only the fields the state machine needs).
struct ExecEvent {
    std::string execId;         // tag 17
    char   ordStatus = '?';     // tag 39
    char   execType = '?';     // tag 150 ('5' = the venue accepted our replace)
    double cumQty = 0;       // tag 14
    double leavesQty = 0;       // tag 151
    double orderQty = 0;       // tag 38 (0 = not given)
    double price = 0;       // tag 44 (0 = not given)
};

enum class ApplyResult { Applied, Duplicate, IllegalTransition, QuantityError };

struct Order {
    std::string clOrdId, symbol;
    char   side = '1';        // '1' Buy, '2' Sell
    double qty = 0;
    double price = 0;          // 0 = market
    double cumQty = 0;
    double leavesQty = 0;
    std::string curClOrdId;                      // the ClOrdID to use as OrigClOrdID next time
    OrdState state = OrdState::PendingNew;
    OrdState prevState = OrdState::PendingNew;   // where to go back to if a cancel/replace is rejected
    bool sendFailed = false;                     // our own send never reached the session
    std::set<std::string> seenExecIds;           // duplicate protection
    std::string lastProblem;                     // why the last event was refused

    // An ExecutionReport arrived. Returns what happened.
    ApplyResult apply(const ExecEvent& e) {
        lastProblem.clear();

        // 1. Same ExecID twice (a resend, or a venue bug): ignore it.
        if (!e.execId.empty() && seenExecIds.count(e.execId)) return ApplyResult::Duplicate;

        // 2. Which state does the venue say we are in?
        OrdState next = fromOrdStatus(e.ordStatus);
        if (next == OrdState::Unknown) {
            lastProblem = std::string("unknown OrdStatus '") + e.ordStatus + "'";
            return ApplyResult::IllegalTransition;
        }

        // 3. Nothing may happen to a finished order.
        if (isTerminal(state)) {
            lastProblem = std::string("order is already ") + toText(state) +
                ", got " + toText(next);
            return ApplyResult::IllegalTransition;
        }

        // 4. Is the move allowed?
        //    A replace that the venue accepted (150=5) reports the order as New or
        //    PartiallyFilled again, which is not a normal move out of PendingReplace.
        bool replaceAccepted = (e.execType == '5');
        bool legal = isLegalTransition(state, next) ||
            (replaceAccepted && state == OrdState::PendingReplace &&
                (next == OrdState::New || next == OrdState::PartiallyFilled));
        if (!legal) {
            lastProblem = std::string("illegal move ") + toText(state) + " -> " + toText(next);
            return ApplyResult::IllegalTransition;
        }

        // 5. CumQty must never go down.
        if (e.cumQty < cumQty) {
            lastProblem = "CumQty went backwards";
            return ApplyResult::QuantityError;
        }

        // Accept the event.
        if ((next == OrdState::PendingCancel || next == OrdState::PendingReplace) && state != next)
            prevState = state;
        state = next;
        cumQty = e.cumQty;
        leavesQty = e.leavesQty;
        if (replaceAccepted) {                       // the replace changed the order itself
            if (e.orderQty > 0) qty = e.orderQty;
            if (e.price > 0)    price = e.price;
        }
        if (!e.execId.empty()) seenExecIds.insert(e.execId);
        return ApplyResult::Applied;
    }

    // We are about to send a cancel. Only allowed on a live order.
    bool requestCancel() {
        if (state != OrdState::New && state != OrdState::PartiallyFilled) return false;
        prevState = state;
        state = OrdState::PendingCancel;
        return true;
    }

    // We are about to send a replace.
    bool requestReplace() {
        if (state != OrdState::New && state != OrdState::PartiallyFilled) return false;
        prevState = state;
        state = OrdState::PendingReplace;
        return true;
    }

    // The venue refused our cancel or replace (OrderCancelReject, 35=9):
    // the order goes back to what it was. If it already moved on (for example
    // it was filled meanwhile), nothing changes.
    bool onCancelReject() {
        if (state == OrdState::PendingCancel || state == OrdState::PendingReplace) {
            state = prevState;
            return true;
        }
        return false;
    }
};