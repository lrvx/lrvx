"""Self-trade prevention across two sub-accounts that share a group.

The group decides whose orders count as "self"; the mode decides what
happens when they cross. The mode is 'none' by default, so grouping the
accounts without choosing one prevents nothing.
"""
import lrvx

MASTER_GROUP = 100


def cross(mode):
    exec = lrvx.SimulatedExecutor()
    exec.set_queue_model("tob", 1)
    exec.set_stp_mode(mode)
    exec.set_stp_group_membership(42, MASTER_GROUP)
    exec.set_stp_group_membership(43, MASTER_GROUP)

    exec.on_best_levels(symbol=1, bid_price=49_000, bid_qty=1.0,
                        ask_price=51_000, ask_qty=1.0)

    # Account 42 rests a bid; account 43 sends an offer that crosses it.
    exec.submit_order(id=1, side="buy", price=50_000.0, quantity=1.0,
                      type="limit", symbol=1, account_id=42)
    exec.submit_order(id=2, side="sell", price=50_000.0, quantity=1.0,
                      type="limit", symbol=1, account_id=43)
    # The market trades through both prices. Only resting orders fill.
    exec.on_trade_qty(1, 50_000.0, 5.0, True)
    exec.on_trade_qty(1, 50_000.0, 5.0, False)
    return sorted(f["order_id"] for f in exec.fills_list())


def main():
    print("mode none          :", cross("none"))
    print("mode cancel_newest :", cross("cancel_newest"))
    assert cross("none") == [1, 2]
    assert cross("cancel_newest") == [1]


if __name__ == "__main__":
    main()
