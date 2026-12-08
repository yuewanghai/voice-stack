#include "delivery_types.h"

#include <QCoreApplication>

#include <type_traits>

static_assert(std::is_copy_constructible_v<voice::delivery::TargetLease>);
static_assert(std::is_move_constructible_v<voice::delivery::TargetLease>);
static_assert(std::is_copy_constructible_v<voice::delivery::Result>);

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);

    voice::delivery::TargetLease lease;
    lease.leaseId = QStringLiteral("contract-check");
    lease.appId = QStringLiteral("editor");
    lease.capturedAt = QDateTime::currentDateTimeUtc();
    lease.expiresAt = lease.capturedAt.addSecs(30);

    if (lease.stateAt() != voice::delivery::TargetLease::State::Valid) {
        return 1;
    }

    lease.markStale();
    if (lease.stateAt() != voice::delivery::TargetLease::State::Stale) {
        return 2;
    }

    voice::delivery::TargetLeaseStore store;
    store.set(lease);
    if (!store.markFocusOut(QStringLiteral("contract-check"))) {
        return 3;
    }
    if (store.current().stateAt() != voice::delivery::TargetLease::State::Stale) {
        return 4;
    }

    return 0;
}
