# Self-trade prevention

When the same account has crossing orders on both sides of a price,
real venues prevent the match — both to avoid fee-wash and to comply
with regulatory wash-trade rules. lrvx simulator now applies one of
four STP modes at order submission.

An order belongs to account 0 unless it says otherwise, so by default
every order on one `SimulatedExecutor` is one account's. For a master
account with sub-accounts see [Multi-account STP](#multi-account-stp).

## Modes

| Mode             | Behaviour                                                         |
|------------------|-------------------------------------------------------------------|
| `none` (default) | Self-match allowed (legacy behaviour).                              |
| `cancel_newest`  | Reject the incoming order with reason `stp_cancel_newest`.          |
| `cancel_oldest`  | Cancel the resting order; the incoming order proceeds normally.      |
| `cancel_both`    | Cancel the resting order and reject the incoming one.                |
| `decrement`      | Cancel the smaller side fully; reduce the larger side by the smaller's qty. |

`decrement` is the most permissive — neither leg blocks the other
completely, both books shrink toward zero. The other three modes
either reject or cancel.

## Apply from a strategy

=== "Python"

    ```python
    --8<-- "examples/python_stp_modes.py"
    ```

=== "Node.js"

    ```javascript
    exec.setSTPMode('cancel_newest');
    ```

=== "Codon"

    ```python
    exec.set_stp_mode("cancel_newest")
    ```

=== "QuickJS"

    ```javascript
    __lrvx_simulated_executor_set_stp_mode(exec, 1);  // 1 = CancelNewest
    ```

=== "C++"

    ```cpp
    sim.setSTPMode(lrvx::STPMode::CancelNewest);
    ```

## Multi-account STP

The simulator keys STP on `Order::accountId` (default 0). Two orders
share an STP scope when:

1. their `accountId` values match, OR
2. both accounts map into the same explicit STP group (configured
   via `setSTPGroupMembership(account_id, group_id)`).

Master / sub-account topologies use the group mechanism: every
sub-account opts into the same group id, and crossings between any
two sub-accounts in that group count as self-trade.

The group only says whose orders count as "self". What happens when they
cross is the mode's business, and the mode is `none` until you set one.
The first order also has to rest: `submit_order` sends a market order
when `type` is left out, even if a price is given, so it fills against the
book at once and leaves the second one nothing to cross.

=== "Python"

    ```python
    --8<-- "examples/python_stp_accounts.py"
    ```

=== "C++"

    ```cpp
    sim.setSTPMode(lrvx::STPMode::CancelNewest);
    sim.setSTPGroupMembership(42, 100);
    sim.setSTPGroupMembership(43, 100);

    order.type = lrvx::OrderType::LIMIT;
    order.accountId = 42;
    sim.submitOrder(order);
    ```

Only Python and C++ can put an account on an order. In Node.js, Codon and
QuickJS every order stays on account 0, so `setSTPGroupMembership` changes
nothing there: with a mode set, all orders on one executor are kept from
trading with each other. Give accounts that may trade with each other
separate executors.

## Notes

- The crossing check uses limit price only. A market order against
  the same account's resting limit triggers STP if the resting price
  is on the opposite side; without a price the simulator skips the
  check (market orders never match against the queue tracker in the
  current simulator anyway, so this corner is theoretical).
- `decrement` mode mutates the resting order's quantity in place
  when the incoming order is smaller. The smaller side's
  REJECTED event carries reason `stp_decrement_newest`; the larger
  side stays in the book at the reduced quantity, and the queue
  tracker shrinks with it so the order cannot trade size it no
  longer has. When the decrement leaves nothing to trade, the
  resting order is cancelled and emits `CANCELED`, the way a venue
  pulls an order decremented to zero.
- STP runs after rate-limit and reduce-only checks, before the
  POST_ONLY / FOK / IOC checks. An incoming order that would be
  rate-limited or rejected as reduce-only never reaches STP, so it
  cannot cancel or shrink a resting order on its way out.
- Cancelled resting orders go through the same path as a user
  cancel — they emit `CANCELED` and disappear from the queue
  tracker / market-position tracker.
