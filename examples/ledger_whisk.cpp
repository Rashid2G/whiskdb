#include "whisk_guest.hpp"

struct Account {
    uint64_t id;
    whisk::Str owner;
    int64_t balance;
};

struct Transfer {
    uint64_t id;
    uint64_t from_id;
    uint64_t to_id;
    int64_t amount;
    int64_t created_at;
};

WHISK_TABLE(g_accounts, "accounts", Account,
            WHISK_PK(Account, id),
            WHISK_COL(Account, owner),
            WHISK_COL(Account, balance));

WHISK_TABLE(g_transfers, "transfers", Transfer,
            WHISK_PK_AUTO(Transfer, id),
            WHISK_COL(Transfer, from_id),
            WHISK_COL(Transfer, to_id),
            WHISK_COL(Transfer, amount),
            WHISK_COL(Transfer, created_at));

WHISK_INIT() {
    if (g_accounts.ensure_exists() < 0) {
        return whisk::err("failed to create accounts table");
    }
    if (g_transfers.ensure_exists(
            WHISK_INDEX("idx_transfers_from", "from_id", whisk::IndexKind::BTree)) < 0) {
        return whisk::err("failed to create transfers table");
    }
    return whisk::ok();
}

WHISK_FUNC(create_account) {
    whisk::Reader args(_args_ptr, _args_len);
    uint64_t id = 0;
    whisk::Str owner;
    int64_t balance = 0;
    if (!args.ReadAll(id, owner, balance)) {
        return whisk::err("expected (u64 id, string owner, i64 balance)");
    }
    if (owner.empty()) {
        return whisk::err("owner must not be empty");
    }
    if (balance < 0) {
        return whisk::err("balance must be non-negative");
    }

    Account acc{id, owner, balance};
    if (g_accounts.insert(acc) < 0) {
        return whisk::err("failed to create account");
    }
    return whisk::ok(id);
}

WHISK_FUNC(transfer_funds) {
    whisk::Reader args(_args_ptr, _args_len);
    uint64_t from_id = 0;
    uint64_t to_id = 0;
    int64_t amount = 0;
    if (!args.ReadAll(from_id, to_id, amount)) {
        return whisk::err("expected (u64 from, u64 to, i64 amount)");
    }
    if (amount <= 0) {
        return whisk::err("amount must be positive");
    }
    if (from_id == to_id) {
        return whisk::err("cannot transfer to self");
    }

    auto sender = g_accounts.find(from_id);
    if (!sender) {
        return whisk::err("sender not found");
    }
    if (sender->balance < amount) {
        return whisk::err("insufficient funds");
    }

    auto receiver = g_accounts.find(to_id);
    if (!receiver) {
        return whisk::err("recipient not found");
    }

    sender->balance -= amount;
    if (g_accounts.update(*sender) < 0) {
        return whisk::err("failed to debit sender");
    }

    receiver->balance += amount;
    if (g_accounts.update(*receiver) < 0) {
        return whisk::err("failed to credit receiver");
    }

    Transfer tx{0, from_id, to_id, amount, whisk::NowMs()};
    if (g_transfers.insert(tx) < 0) {
        return whisk::err("failed to record transfer");
    }

    whisk::LogInfo("transfer committed");
    return whisk::ok(tx.id);
}

WHISK_FUNC(get_balance) {
    whisk::Reader args(_args_ptr, _args_len);
    uint64_t id = 0;
    if (!args.Read(id)) {
        return whisk::err("expected u64 'id'");
    }

    auto acc = g_accounts.find(id);
    if (!acc) {
        return whisk::err("account not found");
    }
    return whisk::ok(acc->balance);
}

WHISK_FUNC(buggy_transfer_trap) {
    whisk::Reader args(_args_ptr, _args_len);
    uint64_t from_id = 1;
    int64_t amount = 100;
    if (!args.Eof()) {
        if (!args.Read(from_id)) return whisk::err("expected u64 'from'");
        if (!args.Eof() && !args.Read(amount)) return whisk::err("expected i64 'amount'");
    }

    if (auto sender = g_accounts.find(from_id)) {
        Account acc = *sender;
        acc.balance -= amount;
        (void)g_accounts.update(acc);
    }
    __builtin_trap();
}

WHISK_FUNC(infinite_loop) {
    whisk::Reader args(_args_ptr, _args_len);
    uint64_t from_id = 1;
    int64_t amount = 100;
    if (!args.Eof()) {
        if (!args.Read(from_id)) return whisk::err("expected u64 'from'");
        if (!args.Eof() && !args.Read(amount)) return whisk::err("expected i64 'amount'");
    }

    if (auto sender = g_accounts.find(from_id)) {
        Account acc = *sender;
        acc.balance -= amount;
        (void)g_accounts.update(acc);
    }

    volatile int x = 0;
    while (true) {
        x = x + 1;
    }
    return whisk::ok();
}

WHISK_EXPORT_META(
    whisk::fn_meta<uint64_t>("create_account", whisk::args(
        whisk::arg<uint64_t>("id"),
        whisk::arg<whisk::Str>("owner"),
        whisk::arg<int64_t>("balance"))),
    whisk::fn_meta<uint64_t>("transfer_funds", whisk::args(
        whisk::arg<uint64_t>("from"),
        whisk::arg<uint64_t>("to"),
        whisk::arg<int64_t>("amount"))),
    whisk::fn_meta<int64_t>("get_balance", whisk::args(
        whisk::arg<uint64_t>("id"))),
    whisk::fn_meta<void>("buggy_transfer_trap", whisk::args(
        whisk::arg<uint64_t>("from"),
        whisk::arg<int64_t>("amount"))),
    whisk::fn_meta<void>("infinite_loop", whisk::args(
        whisk::arg<uint64_t>("from"),
        whisk::arg<int64_t>("amount")))
)

WHISK_TEST(atomic_transfer) {
    Account a1{1, whisk::Str("Alice"), 1000};
    Account a2{2, whisk::Str("Bob"), 500};
    WHISK_ASSERT_EQ(g_accounts.insert(a1), 0);
    WHISK_ASSERT_EQ(g_accounts.insert(a2), 0);

    a1.balance -= 250;
    a2.balance += 250;
    WHISK_ASSERT_EQ(g_accounts.update(a1), 1);
    WHISK_ASSERT_EQ(g_accounts.update(a2), 1);

    Transfer tx{0, 1, 2, 250, 1000};
    WHISK_ASSERT_EQ(g_transfers.insert(tx), 0);
    WHISK_ASSERT(tx.id >= uint64_t{1});

    auto alice = g_accounts.find(uint64_t{1});
    auto bob = g_accounts.find(uint64_t{2});
    WHISK_ASSERT(alice.has_value() && bob.has_value());
    WHISK_ASSERT_EQ(alice->owner, "Alice");
    WHISK_ASSERT_EQ(alice->balance, int64_t{750});
    WHISK_ASSERT_EQ(bob->balance, int64_t{750});
    return whisk::ok();
}
