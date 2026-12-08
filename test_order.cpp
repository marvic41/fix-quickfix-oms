// ============================================================================
// test_order.cpp  -  unit tests for Order.h (no QuickFIX, no framework)
// Build target: order_tests.   Exit code 0 = all passed.
// ============================================================================
#include "Order.h"
#include <iostream>

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::cout << "FAIL line " << __LINE__ << ": " #cond "\n"; ++failures; } } while (0)

static ExecEvent ev(const char* id, char status, double cum, double leaves) {
    ExecEvent e;
    e.execId = id; e.ordStatus = status; e.cumQty = cum; e.leavesQty = leaves;
    return e;
}

// An ExecutionReport that accepts a replace: 150=5, status New or PartiallyFilled again
static ExecEvent evReplace(const char* id, char status, double cum, double leaves,
    double newQty, double newPrice) {
    ExecEvent e = ev(id, status, cum, leaves);
    e.execType = '5';
    e.orderQty = newQty;
    e.price = newPrice;
    return e;
}

static Order makeOrder() {
    Order o;
    o.clOrdId = "ORD1"; o.symbol = "AAPL"; o.qty = 100; o.leavesQty = 100;
    return o;
}

int main() {
    // 1. Happy path: ack, partial fill, final fill
    {
        Order o = makeOrder();
        CHECK(o.apply(ev("1", '0', 0, 100)) == ApplyResult::Applied);
        CHECK(o.state == OrdState::New);
        CHECK(o.apply(ev("2", '1', 40, 60)) == ApplyResult::Applied);
        CHECK(o.state == OrdState::PartiallyFilled && o.cumQty == 40 && o.leavesQty == 60);
        CHECK(o.apply(ev("3", '2', 100, 0)) == ApplyResult::Applied);
        CHECK(o.state == OrdState::Filled);
    }
    // 2. Duplicate ExecID is ignored and changes nothing
    {
        Order o = makeOrder();
        CHECK(o.apply(ev("1", '0', 0, 100)) == ApplyResult::Applied);
        CHECK(o.apply(ev("1", '0', 0, 100)) == ApplyResult::Duplicate);
        CHECK(o.state == OrdState::New);
    }
    // 3. Nothing may happen after the order is finished
    {
        Order o = makeOrder();
        o.apply(ev("1", '2', 100, 0));
        CHECK(o.state == OrdState::Filled);
        CHECK(o.apply(ev("2", '1', 50, 50)) == ApplyResult::IllegalTransition);
        CHECK(o.state == OrdState::Filled);
    }
    // 4. A fill may arrive before the ack; a late ack afterwards is flagged
    {
        Order o = makeOrder();
        CHECK(o.apply(ev("1", '1', 40, 60)) == ApplyResult::Applied);
        CHECK(o.state == OrdState::PartiallyFilled);
        CHECK(o.apply(ev("2", '0', 0, 100)) == ApplyResult::IllegalTransition);
        CHECK(o.state == OrdState::PartiallyFilled);
    }
    // 5. Cancel race: the fill wins, the later cancel reject changes nothing
    {
        Order o = makeOrder();
        o.apply(ev("1", '0', 0, 100));
        CHECK(o.requestCancel());
        CHECK(o.state == OrdState::PendingCancel);
        CHECK(o.apply(ev("2", '2', 100, 0)) == ApplyResult::Applied);
        CHECK(o.state == OrdState::Filled);
        CHECK(!o.onCancelReject());
        CHECK(o.state == OrdState::Filled);
    }
    // 6. Cancel rejected: the order goes back to where it was
    {
        Order o = makeOrder();
        o.apply(ev("1", '0', 0, 100));
        o.apply(ev("2", '1', 40, 60));
        CHECK(o.requestCancel());
        CHECK(o.onCancelReject());
        CHECK(o.state == OrdState::PartiallyFilled);
    }
    // 7. CumQty going backwards is refused
    {
        Order o = makeOrder();
        o.apply(ev("1", '0', 0, 100));
        o.apply(ev("2", '1', 40, 60));
        CHECK(o.apply(ev("3", '1', 20, 80)) == ApplyResult::QuantityError);
        CHECK(o.cumQty == 40);
    }
    // 8. Cannot cancel a finished order, or one not yet acknowledged
    {
        Order o = makeOrder();
        CHECK(!o.requestCancel());                 // still PendingNew
        o.apply(ev("1", '2', 100, 0));
        CHECK(!o.requestCancel());                 // Filled
    }
    // 9. Reject from PendingNew is final
    {
        Order o = makeOrder();
        CHECK(o.apply(ev("1", '8', 0, 0)) == ApplyResult::Applied);
        CHECK(o.state == OrdState::Rejected);
        CHECK(o.apply(ev("2", '0', 0, 100)) == ApplyResult::IllegalTransition);
    }
    // 10. Unknown OrdStatus value
    {
        Order o = makeOrder();
        CHECK(o.apply(ev("1", 'Z', 0, 100)) == ApplyResult::IllegalTransition);
        CHECK(o.state == OrdState::PendingNew);
    }

    // 11. Cancel accepted: PendingCancel -> Canceled
    {
        Order o = makeOrder();
        o.apply(ev("1", '0', 0, 100));
        CHECK(o.requestCancel());
        CHECK(o.apply(ev("2", '4', 0, 0)) == ApplyResult::Applied);
        CHECK(o.state == OrdState::Canceled);
    }
    // 12. Replace accepted on a New order: back to New with the new quantity and price
    {
        Order o = makeOrder();
        o.apply(ev("1", '0', 0, 100));
        CHECK(o.requestReplace());
        CHECK(o.state == OrdState::PendingReplace);
        CHECK(o.apply(evReplace("2", '0', 0, 150, 150, 11.5)) == ApplyResult::Applied);
        CHECK(o.state == OrdState::New && o.qty == 150 && o.price == 11.5 && o.leavesQty == 150);
    }
    // 13. Replace accepted on a partly filled order: stays PartiallyFilled
    {
        Order o = makeOrder();
        o.apply(ev("1", '0', 0, 100));
        o.apply(ev("2", '1', 40, 60));
        CHECK(o.requestReplace());
        CHECK(o.apply(evReplace("3", '1', 40, 110, 150, 0)) == ApplyResult::Applied);
        CHECK(o.state == OrdState::PartiallyFilled && o.qty == 150 && o.cumQty == 40 && o.leavesQty == 110);
    }
    // 14. Replace rejected: the order goes back to where it was
    {
        Order o = makeOrder();
        o.apply(ev("1", '0', 0, 100));
        CHECK(o.requestReplace());
        CHECK(o.onCancelReject());
        CHECK(o.state == OrdState::New);
    }
    // 15. A replace report nobody asked for is refused
    {
        Order o = makeOrder();
        o.apply(ev("1", '0', 0, 100));
        CHECK(o.apply(evReplace("2", '0', 0, 150, 150, 0)) == ApplyResult::IllegalTransition);
        CHECK(o.qty == 100);
    }
    // 16. A fill can arrive while a replace is pending
    {
        Order o = makeOrder();
        o.apply(ev("1", '0', 0, 100));
        CHECK(o.requestReplace());
        CHECK(o.apply(ev("2", '2', 100, 0)) == ApplyResult::Applied);
        CHECK(o.state == OrdState::Filled);
        CHECK(!o.onCancelReject());
    }

    // 17. A reject for a duplicate order carries the id of a LIVE order: it must not kill it
    {
        Order o = makeOrder();
        o.apply(ev("1", '0', 0, 100));
        CHECK(o.apply(ev("2", '8', 0, 0)) == ApplyResult::IllegalTransition);
        CHECK(o.state == OrdState::New);
        CHECK(o.apply(ev("3", '2', 100, 0)) == ApplyResult::Applied);   // and it still works
        CHECK(o.state == OrdState::Filled);
    }
    // 18. The same fill twice does not count twice
    {
        Order o = makeOrder();
        o.apply(ev("1", '0', 0, 100));
        CHECK(o.apply(ev("2", '1', 40, 60)) == ApplyResult::Applied);
        CHECK(o.apply(ev("2", '1', 40, 60)) == ApplyResult::Duplicate);
        CHECK(o.cumQty == 40 && o.leavesQty == 60);
    }
    // 19. Fill first, ack second: the late ack is refused, the order stays Filled
    {
        Order o = makeOrder();
        CHECK(o.apply(ev("2", '2', 100, 0)) == ApplyResult::Applied);
        CHECK(o.apply(ev("1", '0', 0, 100)) == ApplyResult::IllegalTransition);
        CHECK(o.state == OrdState::Filled && o.cumQty == 100);
    }

    if (failures == 0) std::cout << "All order tests passed.\n";
    else std::cout << failures << " check(s) FAILED.\n";
    return failures == 0 ? 0 : 1;
}