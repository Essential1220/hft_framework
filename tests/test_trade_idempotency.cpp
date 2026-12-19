#include "engine/trading_engine.h"
#include "strategy/strategy_base.h"
#include "common/config_store.h"
#include "fakes/fake_md_gateway.h"
#include "fakes/fake_trade_gateway.h"

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <thread>

namespace {
using namespace hft;
void check(bool condition, const char* what) {
    if (!condition) throw std::runtime_error(what);
}

class SnapshotGateway : public FakeTradeGateway {
public:
    void init(const Config& cfg, const std::string& section, TradingEngine* e,
              const std::string& account) override {
        FakeTradeGateway::init(cfg, section, e, account);
        account_ = account;
    }
    int query_account() override {
        AccountInfo info{};
        safe_copy(info.account_id, account_.c_str(), sizeof(info.account_id));
        engine()->apply_account_snapshot(info);
        return 0;
    }
    int query_position(const std::string& = "") override {
        engine()->apply_position_snapshot(account_, {});
        return 0;
    }
    int query_active_orders() override {
        engine()->apply_active_orders_snapshot(account_, {});
        return 0;
    }
private:
    std::string account_;
};

class FillObserver : public StrategyBase {
public:
    void on_init() override {}
    void on_tick(const TickData&) override {}
    void on_trade(const TradeInfo&) override { ++fills; }
    void on_order(const OrderInfo& o) override {
        if (std::strncmp(o.order_ref, "bar-", 4) == 0) {
            std::lock_guard<std::mutex> lk(mu);
            ++barriers;
            cv.notify_all();
        }
    }
    void await(size_t target) {
        std::unique_lock<std::mutex> lk(mu);
        check(cv.wait_for(lk, std::chrono::seconds(3), [&]{ return barriers >= target; }),
              "did not drain the transaction event queue");
    }
    std::atomic<size_t> fills{0};
private:
    std::mutex mu;
    std::condition_variable cv;
    size_t barriers = 0;
};

struct Fixture {
    const std::filesystem::path temp = "trade-idempotency-fixture";
    ConfigStore store;
    std::unique_ptr<TradingEngine> engine;
    std::shared_ptr<FillObserver> obs;
    size_t seq = 0;

    Fixture() {
        std::filesystem::create_directories(temp);
        const auto config = temp / "offline.ini";
        std::ofstream f(config);
        f << "[Accounts]\nList = acct\nMarketDataAccount = acct\nacct.Gateway = CTP\n"
          << "[CTP.acct]\nUserID = fake\nPassword =\n"
          << "[Strategies]\nList = alpha\n[Strategy.alpha]\nType = simple\n"
          << "Instruments = rb2510\nOrderSize = 1\n"
          << "[Metrics]\nPort = 0\n"
          << "[Runtime]\nStateFile = trade-idempotency-fixture/state.dat\n";
        f.close();
        engine = std::make_unique<TradingEngine>();
        engine->set_md_gateway(std::make_unique<FakeMdGateway>());
        engine->get_account_manager().register_gateway_factory(
            [](const std::string&){ return std::make_unique<SnapshotGateway>(); });
        check(store.init((temp / "fills.sqlite").string()), "test DB initialization");
        engine->set_config_store(&store);
        check(engine->init(config.string()), "offline engine initialization");
        obs = std::make_shared<FillObserver>();
        obs->configure_context("alpha", "acct", {"rb2510"});
        check(engine->add_strategy(obs), "attach counting strategy");
        check(engine->start(), "offline engine startup with fake gateways");
    }
    ~Fixture() {
        engine.reset();
        store.shutdown();
        std::error_code ec;
        std::filesystem::remove_all(temp, ec);
    }
    OrderInfo order(const char* ref, int qty) {
        OrderInfo o{};
        safe_copy(o.account_id, "acct", sizeof(o.account_id));
        safe_copy(o.instrument_id, "rb2510", sizeof(o.instrument_id));
        safe_copy(o.exchange_id, "SHFE", sizeof(o.exchange_id));
        safe_copy(o.strategy_id, "alpha", sizeof(o.strategy_id));
        safe_copy(o.order_ref, ref, sizeof(o.order_ref));
        safe_copy(o.order_sys_id, ref, sizeof(o.order_sys_id));
        o.direction = Direction::Buy;
        o.offset = Offset::Open;
        o.front_id = 1;
        o.session_id = 100;
        o.status = OrderStatus::Submitted;
        o.total_volume = qty;
        return o;
    }
    void barrier() {
        const auto ref = "bar-" + std::to_string(++seq);
        engine->on_order(order(ref.c_str(), 1));
        obs->await(seq);
    }
};

TradeInfo fill(const char* id, const char* ref, int quantity) {
    TradeInfo t{};
    safe_copy(t.account_id, "acct", sizeof(t.account_id));
    safe_copy(t.instrument_id, "rb2510", sizeof(t.instrument_id));
    safe_copy(t.exchange_id, "SHFE", sizeof(t.exchange_id));
    safe_copy(t.trade_id, id, sizeof(t.trade_id));
    safe_copy(t.order_ref, ref, sizeof(t.order_ref));
    safe_copy(t.trading_day, "20261221", sizeof(t.trading_day));
    safe_copy(t.order_sys_id, ref, sizeof(t.order_sys_id));
    t.direction = Direction::Buy;
    t.offset = Offset::Open;
    t.price = 3500;
    t.volume = quantity;
    return t;
}
} // namespace

void test_trade_idempotency_engine_fanout() {
    Fixture f;
    f.engine->get_algo_order_mgr().create_iceberg("rb2510", "acct", Direction::Buy,
        Offset::Open, 3500, 5, 5, [](const OrderRequest&) {
            SendOrderResult r{}; r.order_ref = "ord1"; return r;
        });
    // Another logical account has the same reference; it must not receive the delta.
    f.engine->get_algo_order_mgr().create_iceberg("rb2510", "other", Direction::Buy,
        Offset::Open, 3500, 5, 5, [](const OrderRequest&) {
            SendOrderResult r{}; r.order_ref = "ord1"; return r;
        });
    f.engine->on_order(f.order("ord1", 5));
    const auto a = fill("T001", "ord1", 2);
    f.engine->on_trade(a);
    f.engine->on_trade(a);
    f.barrier();
    check(f.engine->get_position("rb2510", Direction::Buy, "acct").total == 2,
          "duplicate partial fill changed position");
    OrderInfo current{};
    auto* acct = f.engine->get_account_manager().find_account("acct");
    check(acct->order_mgr.get_order_copy("ord1", current) && current.traded_volume == 2,
          "unique partial fill did not update the local order exactly once");
    const auto b = fill("T002", "ord1", 3);
    // Two producers share the account's ingress queue; they may race to enqueue.
    std::thread primary([&] { for (int i = 0; i < 128; ++i) f.engine->on_trade(b); });
    std::thread secondary([&] { for (int i = 0; i < 128; ++i) f.engine->on_trade(b); });
    primary.join();
    secondary.join();
    f.barrier();
    check(acct->duplicate_fills.load() == 256, "two producers lost fills or bypassed dedup");
    check(!f.engine->has_trade_queue_overflow(), "test flood overflowed trade queue");
    check(f.engine->get_position("rb2510", Direction::Buy, "acct").total == 5,
          "unique fills must sum to 5");
    check(acct->order_mgr.get_order_copy("ord1", current) &&
          current.traded_volume == 5 && current.status == OrderStatus::AllTraded,
          "local order not filled exactly");
    const auto algo = f.engine->get_algo_order_mgr().get_all();
    check(algo.size() == 2 && algo[0].filled_volume == 5 && algo[1].filled_volume == 0 &&
          algo[0].status == AlgoOrderStatus::Completed, "algorithm parent was double counted or crossed accounts");
    check(f.obs->fills.load() == 2, "strategy callback must run twice total");
    const auto performance = f.engine->get_strategy_performance("alpha");
    check(performance.size() == 1 && performance.front().trade_count == 2,
          "strategy statistics must count unique fills");
    check(f.engine->get_recent_trades("acct").size() == 2, "recent trades contain duplicate");
    f.engine->stop();
    f.engine->set_config_store(nullptr);
    f.store.shutdown();
    check(f.store.init((f.temp / "fills.sqlite").string()), "reopen test database");
    const auto records = f.store.query_trades("20261221");
    check(records.size() == 2, "SQLite must store two unique fills on broker trading day");
    check(f.store.query_trades().size() == 2, "SQLite persisted duplicate side effects");
}

void test_trade_idempotency_ledger_identity_and_capacity() {
    using R = TradeLedger::Result;
    TradeLedger ledger(3);
    auto a = fill("  00017  ", "orig", 2);
    const auto first = ledger.reserve_fill(a);
    check(first.result == R::New, "first fill must reserve");
    auto duplicate = fill("00017", "different local ref", 2);
    safe_copy(duplicate.order_sys_id, a.order_sys_id, sizeof(duplicate.order_sys_id));
    check(ledger.classify(duplicate) == R::Uncertain, "reservation alone must not count as applied");
    ledger.mark_applied(first);
    check(ledger.reserve_fill(duplicate).result == R::Duplicate, "padding/local reference must not split identity");
    duplicate.volume = 3;
    check(ledger.reserve_fill(duplicate).result == R::Conflict, "different economics must not be silently deduped");
    auto other_exchange = a;
    safe_copy(other_exchange.exchange_id, "DCE", sizeof(other_exchange.exchange_id));
    check(ledger.reserve_fill(other_exchange).result == R::New, "separate exchanges must not collide");
    auto other_day = a;
    safe_copy(other_day.trading_day, "20261222", sizeof(other_day.trading_day));
    check(ledger.reserve_fill(other_day).result == R::New, "different trading days must not collide");
    auto paper = a;
    paper.simulated = true;
    check(ledger.classify(paper) == R::New, "paper fill must not share broker namespace");
    check(ledger.reserve_fill(paper).result == R::Full, "capacity must refuse new entries, not clear the set");
    check(ledger.classify(a) == R::Duplicate, "capacity must retain prior entries");
    a.trading_day[0] = '\0';
    check(ledger.classify(a) == R::Invalid, "missing broker day must not be guessed");
    a = fill("", "no-id", 1);
    check(ledger.classify(a) == R::Invalid, "empty ID must not bypass the gate");
    TradeLedger other_account;
    check(other_account.reserve_fill(duplicate).result == R::New, "account-scoped ledger must not share fills");
}

void test_trade_idempotency_growth_preserves_tickets() {
    using R = TradeLedger::Result;
    constexpr int capacity = 6000;
    TradeLedger ledger(capacity);
    const auto seed = fill("seed", "long-lived-reservation", 1);
    const auto first = ledger.reserve_fill(seed);
    check(first.result == R::New, "seed not reserved");
    for (int i = 1; i < capacity; ++i) {
        const auto id = "fill-" + std::to_string(i);
        const auto t = fill(id.c_str(), "many-same-prefix", 1);
        const auto ticket = ledger.reserve_fill(t);
        check(ticket.result == R::New, "growth rejected a distinct fill");
        ledger.mark_applied(ticket);
    }
    check(ledger.classify(seed) == R::Uncertain, "growth corrupted pending reservation");
    ledger.mark_applied(first);
    check(ledger.classify(seed) == R::Duplicate, "ticket did not survive growth");
    for (int i = 1; i < capacity; ++i) {
        const auto id = "fill-" + std::to_string(i);
        check(ledger.classify(fill(id.c_str(), "many-same-prefix", 1)) == R::Duplicate,
              "growth lost an already applied fill");
    }
    check(ledger.reserve_fill(fill("next", "after-capacity", 1)).result == R::Full,
          "growth allowed capacity to be exceeded");
}

void test_trade_idempotency_unmatched_close_and_reconnect_fence() {
    Fixture f;
    auto external = fill("EXT001", "none-local", 4);
    safe_copy(external.strategy_id, "alpha", sizeof(external.strategy_id));
    f.engine->on_trade(external);
    f.engine->on_trade(external);
    f.barrier();
    auto* acct = f.engine->get_account_manager().find_account("acct");
    check(f.engine->get_position("rb2510", Direction::Buy, "acct").total == 4,
          "valid orphan must update position once");
    check(f.obs->fills.load() == 0, "orphan must not notify an unproven strategy");
    check(acct->unattributed_fills.load() == 1, "orphan accounting must be visible");
    f.engine->on_order(f.order("none-local", 4));
    f.engine->on_trade(external);
    f.barrier();
    check(f.engine->get_position("rb2510", Direction::Buy, "acct").total == 4,
          "late order plus repeated fill must not add position again");

    auto close_order = f.order("close-a", 2);
    close_order.offset = Offset::CloseToday;
    close_order.direction = Direction::Sell;
    f.engine->on_order(close_order);
    auto close = fill("CLS001", "close-a", 1);
    close.offset = Offset::CloseToday;
    close.direction = Direction::Sell;
    f.engine->on_trade(close);
    f.engine->on_trade(close);
    f.barrier();
    auto p = f.engine->get_position("rb2510", Direction::Buy, "acct");
    check(p.total == 3 && p.today == 3 && p.yesterday == 0, "duplicate close changed today position");
    check(f.obs->fills.load() == 1, "matched close should notify exactly once");

    f.engine->on_trade_reconnected("acct", 1, 101, 100);
    auto uncertain = fill("RNEW001", "new-after-sync", 1);
    f.engine->on_trade(close);
    f.engine->on_trade(uncertain);
    f.barrier();
    check(acct->trade_reconciliation_required.load(), "reconnect without fill watermark must remain fenced");
    check(acct->quarantined_fills.load() == 1 && acct->duplicate_fills.load() == 4,
          "reconnect must retain old keys and quarantine a novel uncertain fill");
    check(f.engine->get_recent_trades("acct").size() == 2,
          "reconnect replay or unresolved fill changed recent history");
}

void test_trade_idempotency_checked_close_buckets() {
    PositionManager manager;
    auto pos = PositionInfo{};
    safe_copy(pos.instrument_id, "rb2510", sizeof(pos.instrument_id));
    pos.direction = Direction::Buy;
    pos.today = 1;
    pos.yesterday = 3;
    pos.total = 4;
    manager.replace_positions({pos});
    auto close = fill("close-bucket", "external", 2);
    close.direction = Direction::Sell;
    close.offset = Offset::CloseToday;
    check(!manager.apply_checked_trade(close), "cannot consume yesterday for an invalid close-today fill");
    auto after = manager.get_position("rb2510", Direction::Buy);
    check(after.today == 1 && after.yesterday == 3 && after.total == 4,
          "failed close must not mutate the position");
    close.offset = Offset::CloseYesterday;
    check(manager.apply_checked_trade(close), "valid close-yesterday must project");
    after = manager.get_position("rb2510", Direction::Buy);
    check(after.today == 1 && after.yesterday == 1 && after.total == 2,
          "close-yesterday changed the wrong position bucket");
}
