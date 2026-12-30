#include "contract/driver_contract.hpp"

#include <algorithm>
#include <mutex>
#include <set>

#include <catch2/catch_test_macros.hpp>

namespace otgate::test::contract {
namespace {

using driver::BrowseEntry;
using driver::ConnectionState;
using driver::IDriver;
using driver::NodeRef;
using driver::SubscribeOptions;
using driver::WriteRequest;

/// Connect, or fail the test here rather than ten assertions later with a
/// message that says nothing about the cause.
void mustConnect(DriverHarness& harness) {
    const auto status = harness.driver.connect(harness.config());
    INFO("connect failed: " << status.toString());
    REQUIRE(status);
    REQUIRE(harness.driver.state() == ConnectionState::Connected);
}

/// Every entry reachable from the root, found by a bounded recursive walk.
///
/// Bounded deliberately: a driver whose browse does not terminate must fail the
/// test rather than hang CI, where a hang costs a timeout per job and tells you
/// nothing about which driver broke.
struct WalkResult {
    std::vector<BrowseEntry> values;
    std::vector<BrowseEntry> folders;
    std::size_t visits{0};
    bool hitLimit{false};
};

WalkResult walk(IDriver& driver, const NodeRef& root, std::size_t limit = 2000) {
    WalkResult result;
    std::set<std::string> seen;
    std::vector<NodeRef> pending{root};

    while (!pending.empty()) {
        if (result.visits >= limit) {
            result.hitLimit = true;
            break;
        }
        const NodeRef parent = pending.back();
        pending.pop_back();
        ++result.visits;

        std::string cursor;
        for (;;) {
            auto page = driver.browse(parent, cursor);
            if (!page) {
                // Not every node can be browsed - a leaf in some protocols
                // refuses - which is not a contract violation by itself.
                break;
            }
            for (const auto& entry : page->entries) {
                // A protocol whose address space is a graph (UA references
                // are) will legitimately show a node twice. Visiting it twice
                // is the bug; reporting it twice is not.
                if (!seen.insert(entry.node.address).second) {
                    continue;
                }
                if (entry.isValue) {
                    result.values.push_back(entry);
                }
                if (entry.hasChildren) {
                    result.folders.push_back(entry);
                    pending.push_back(entry.node);
                }
            }
            if (page->nextCursor.empty()) {
                break;
            }
            cursor = page->nextCursor;
        }
    }
    return result;
}

/// Collects what a subscription delivers.
class Collector {
public:
    [[nodiscard]] driver::DataCallback callback() {
        return [this](std::span<const NodeRef> nodes, std::span<const VQT> values) {
            const std::lock_guard lock{mutex_};
            for (std::size_t i = 0; i < values.size(); ++i) {
                addresses_.emplace_back(nodes[i].address);
                values_.push_back(values[i]);
            }
            ++batches_;
        };
    }

    [[nodiscard]] std::size_t count() const {
        const std::lock_guard lock{mutex_};
        return values_.size();
    }
    [[nodiscard]] std::size_t batches() const {
        const std::lock_guard lock{mutex_};
        return batches_;
    }
    [[nodiscard]] std::vector<std::string> addresses() const {
        const std::lock_guard lock{mutex_};
        return addresses_;
    }
    [[nodiscard]] std::vector<VQT> values() const {
        const std::lock_guard lock{mutex_};
        return values_;
    }
    void reset() {
        const std::lock_guard lock{mutex_};
        addresses_.clear();
        values_.clear();
        batches_ = 0;
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::string> addresses_;
    std::vector<VQT> values_;
    std::size_t batches_{0};
};

}  // namespace

// ---------------------------------------------------------------------------
// Identity and lifecycle
// ---------------------------------------------------------------------------

void infoIsWellFormed(DriverHarness& harness) {
    const auto info = harness.driver.info();
    REQUIRE_FALSE(info.id.empty());
    REQUIRE_FALSE(info.name.empty());
    REQUIRE_FALSE(info.version.empty());

    // A driver that can neither be polled nor subscribed to cannot produce a
    // value at all, so it has no reason to exist.
    REQUIRE((info.capabilities.poll || info.capabilities.subscribe));

    // Stable across calls: the Connector caches it, and a driver whose
    // capabilities changed between two calls would be routed one way and
    // behave another.
    const auto again = harness.driver.info();
    REQUIRE(again.id == info.id);
    REQUIRE(again.capabilities.toBits() == info.capabilities.toBits());
}

void connectReachesConnected(DriverHarness& harness) {
    REQUIRE(harness.driver.state() == ConnectionState::Disconnected);
    mustConnect(harness);
    REQUIRE(harness.driver.disconnect());
    REQUIRE(harness.driver.state() == ConnectionState::Disconnected);
}

void connectAndDisconnectAreIdempotent(DriverHarness& harness) {
    // A Connector retries on a schedule and does not track whether its last
    // attempt is still in flight, so a second connect must not fault a working
    // session or leak the first one.
    mustConnect(harness);
    const auto second = harness.driver.connect(harness.config());
    INFO("second connect: " << second.toString());
    REQUIRE(second);
    REQUIRE(harness.driver.state() == ConnectionState::Connected);

    // Still usable afterwards: "idempotent" is not satisfied by returning Good
    // and quietly breaking the session.
    if (harness.driver.info().capabilities.poll) {
        const auto values =
            harness.driver.read(std::vector<NodeRef>{harness.writableNode()});
        REQUIRE(values.hasValue());
    }

    REQUIRE(harness.driver.disconnect());
    REQUIRE(harness.driver.disconnect());
    REQUIRE(harness.driver.state() == ConnectionState::Disconnected);
}

void operationsRefuseBeforeConnect(DriverHarness& harness) {
    const auto caps = harness.driver.info().capabilities;
    REQUIRE(harness.driver.state() == ConnectionState::Disconnected);

    const std::vector<NodeRef> nodes{harness.writableNode()};

    if (caps.poll) {
        const auto values = harness.driver.read(nodes);
        REQUIRE_FALSE(values.hasValue());
        REQUIRE(isBad(values.code()));
    }
    if (caps.write) {
        const std::vector<WriteRequest> requests{
            WriteRequest{harness.writableNode(), harness.writableValue()}};
        const auto statuses = harness.driver.write(requests);
        REQUIRE_FALSE(statuses.hasValue());
        REQUIRE(isBad(statuses.code()));
    }
    if (caps.browse) {
        const auto page = harness.driver.browse(harness.browseRoot(), {});
        REQUIRE_FALSE(page.hasValue());
        REQUIRE(isBad(page.code()));
    }
    if (caps.subscribe) {
        Collector collector;
        const auto status =
            harness.driver.subscribe(nodes, SubscribeOptions{}, collector.callback());
        REQUIRE_FALSE(status);
        REQUIRE(isBad(status.code()));
        REQUIRE(collector.count() == 0);
    }
}

void reconnectWorks(DriverHarness& harness) {
    mustConnect(harness);
    REQUIRE(harness.driver.disconnect());
    mustConnect(harness);

    if (harness.driver.info().capabilities.poll) {
        const auto values =
            harness.driver.read(std::vector<NodeRef>{harness.writableNode()});
        REQUIRE(values.hasValue());
        REQUIRE(values->size() == 1);
    }
    REQUIRE(harness.driver.disconnect());
}

// ---------------------------------------------------------------------------
// Capability honesty
// ---------------------------------------------------------------------------

void declaredCapabilitiesMatchBehaviour(DriverHarness& harness) {
    const auto caps = harness.driver.info().capabilities;
    mustConnect(harness);

    const std::vector<NodeRef> nodes{harness.writableNode()};

    // Each check runs in both directions: a declared capability must work, and
    // an undeclared one must refuse with BadNotSupported specifically - not
    // some other Bad code a caller might retry forever, and above all not Good.

    {
        const auto page = harness.driver.browse(harness.browseRoot(), {});
        if (caps.browse) {
            INFO("declares browse: " << page.status().toString());
            REQUIRE(page.hasValue());
        } else {
            REQUIRE(page.code() == StatusCode::BadNotSupported);
        }
    }
    {
        const auto values = harness.driver.read(nodes);
        if (caps.poll) {
            INFO("declares poll: " << values.status().toString());
            REQUIRE(values.hasValue());
        } else {
            REQUIRE(values.code() == StatusCode::BadNotSupported);
        }
    }
    {
        const std::vector<WriteRequest> requests{
            WriteRequest{harness.writableNode(), harness.writableValue()}};
        const auto statuses = harness.driver.write(requests);
        if (caps.write) {
            INFO("declares write: " << statuses.status().toString());
            REQUIRE(statuses.hasValue());
        } else {
            REQUIRE(statuses.code() == StatusCode::BadNotSupported);
        }
    }
    {
        Collector collector;
        const auto status =
            harness.driver.subscribe(nodes, SubscribeOptions{}, collector.callback());
        if (caps.subscribe) {
            INFO("declares subscribe: " << status.toString());
            REQUIRE(status);
            // Declaring it is not enough: it has to deliver. A driver that
            // accepts a subscription and never publishes looks healthy forever
            // while archiving nothing.
            harness.advance();
            REQUIRE(collector.count() > 0);
            REQUIRE(harness.driver.unsubscribeAll());
        } else {
            REQUIRE(status.code() == StatusCode::BadNotSupported);
        }
    }

    REQUIRE(harness.driver.disconnect());
}

// ---------------------------------------------------------------------------
// Browse
// ---------------------------------------------------------------------------

void browseReturnsUsableNodes(DriverHarness& harness) {
    if (!harness.driver.info().capabilities.browse) {
        return;
    }
    mustConnect(harness);

    const auto found = walk(harness.driver, harness.browseRoot());
    REQUIRE_FALSE(found.hitLimit);
    REQUIRE_FALSE(found.values.empty());

    for (const auto& entry : found.values) {
        INFO("entry " << entry.name);
        REQUIRE_FALSE(entry.node.address.empty());
        REQUIRE_FALSE(entry.name.empty());
        // A value entry claiming no type gives the Connector nothing to build a
        // SourceItem from.
        REQUIRE(entry.type != DataType::Null);
    }

    // The addresses browse hands out must be the addresses read accepts.
    // Discovery materialises SourceItems straight from a browse, so an address
    // that browse reports and read rejects breaks auto-discovery end to end.
    if (harness.driver.info().capabilities.poll) {
        std::vector<NodeRef> refs;
        refs.reserve(found.values.size());
        for (const auto& entry : found.values) {
            refs.push_back(entry.node);
        }
        const auto values = harness.driver.read(refs);
        REQUIRE(values.hasValue());
        REQUIRE(values->size() == refs.size());
        for (std::size_t i = 0; i < values->size(); ++i) {
            INFO("browsed address not readable: " << refs[i].address);
            REQUIRE((*values)[i].quality != StatusCode::BadNodeIdUnknown);
        }
    }

    REQUIRE(harness.driver.disconnect());
}

void browsePagingTerminates(DriverHarness& harness) {
    if (!harness.driver.info().capabilities.browse) {
        return;
    }
    mustConnect(harness);

    std::vector<std::string> seen;
    std::string cursor;
    int pages = 0;
    constexpr int kMaxPages = 500;

    for (;;) {
        auto page = harness.driver.browse(harness.browseRoot(), cursor);
        INFO("page " << pages << ": " << page.status().toString());
        REQUIRE(page.hasValue());
        ++pages;

        for (const auto& entry : page->entries) {
            // Pages must not overlap. An overlapping page means a caller
            // materialising SourceItems from a browse creates duplicates.
            INFO("duplicate across pages: " << entry.node.address);
            REQUIRE(std::ranges::find(seen, entry.node.address) == seen.end());
            seen.push_back(entry.node.address);
        }

        if (page->nextCursor.empty()) {
            break;
        }
        cursor = page->nextCursor;
        REQUIRE(pages < kMaxPages);
    }

    REQUIRE(pages >= 1);
    REQUIRE_FALSE(seen.empty());

    // The same walk again returns the same set: a browse that is not
    // repeatable cannot be the basis of a config diff.
    std::vector<std::string> again;
    cursor.clear();
    for (;;) {
        auto page = harness.driver.browse(harness.browseRoot(), cursor);
        REQUIRE(page.hasValue());
        for (const auto& entry : page->entries) {
            again.push_back(entry.node.address);
        }
        if (page->nextCursor.empty()) {
            break;
        }
        cursor = page->nextCursor;
    }
    std::ranges::sort(seen);
    std::ranges::sort(again);
    REQUIRE(seen == again);

    REQUIRE(harness.driver.disconnect());
}

void recursiveBrowseTerminates(DriverHarness& harness) {
    if (!harness.driver.info().capabilities.browse) {
        return;
    }
    mustConnect(harness);

    const auto found = walk(harness.driver, harness.browseRoot());
    INFO("recursive browse visited " << found.visits << " nodes");
    REQUIRE_FALSE(found.hitLimit);

    // Addresses are unique across the whole walk, not just within a page.
    std::vector<std::string> addresses;
    addresses.reserve(found.values.size());
    for (const auto& entry : found.values) {
        addresses.push_back(entry.node.address);
    }
    for (const auto& entry : found.folders) {
        addresses.push_back(entry.node.address);
    }
    const auto before = addresses.size();
    std::ranges::sort(addresses);
    const auto [first, last] = std::ranges::unique(addresses);
    addresses.erase(first, last);
    REQUIRE(addresses.size() == before);

    REQUIRE(harness.driver.disconnect());
}

void malformedBrowseCursorIsRefused(DriverHarness& harness) {
    if (!harness.driver.info().capabilities.browse) {
        return;
    }
    mustConnect(harness);

    // Treating a bad cursor as "start again" makes a paging loop restart
    // silently and never terminate, which presents as a hung Connector rather
    // than as an error.
    const auto page = harness.driver.browse(harness.browseRoot(), "not-a-cursor");
    REQUIRE_FALSE(page.hasValue());
    REQUIRE(isBad(page.code()));

    REQUIRE(harness.driver.disconnect());
}

// ---------------------------------------------------------------------------
// Read
// ---------------------------------------------------------------------------

void readReturnsOneValuePerNodeInOrder(DriverHarness& harness) {
    if (!harness.driver.info().capabilities.poll) {
        return;
    }
    mustConnect(harness);

    const NodeRef known = harness.writableNode();
    const NodeRef unknown{"/does/not/exist/at/all", 0};

    // Deliberately interleaved: a driver that drops failures and returns a
    // compacted array puts the third node's value on the second node - silent
    // data corruption that nothing downstream can detect, because both values
    // are individually plausible.
    const std::vector<NodeRef> nodes{known, unknown, known};
    const auto values = harness.driver.read(nodes);
    INFO(values.status().toString());
    REQUIRE(values.hasValue());
    REQUIRE(values->size() == nodes.size());
    REQUIRE(isBad((*values)[1].quality));
    REQUIRE_FALSE(isBad((*values)[0].quality));
    REQUIRE_FALSE(isBad((*values)[2].quality));

    REQUIRE(harness.driver.disconnect());
}

void readOfUnknownNodeIsBadQualityNotFailure(DriverHarness& harness) {
    if (!harness.driver.info().capabilities.poll) {
        return;
    }
    mustConnect(harness);

    // One bad address in a batch of 500 must not cost the other 499: a polled
    // datasource with one deleted tag would otherwise archive nothing at all.
    const std::vector<NodeRef> nodes{NodeRef{"/nope", 0}};
    const auto values = harness.driver.read(nodes);
    REQUIRE(values.hasValue());
    REQUIRE(values->size() == 1);
    REQUIRE(isBad((*values)[0].quality));

    REQUIRE(harness.driver.disconnect());
}

void readOfNothingSucceeds(DriverHarness& harness) {
    if (!harness.driver.info().capabilities.poll) {
        return;
    }
    mustConnect(harness);

    const auto values = harness.driver.read(std::span<const NodeRef>{});
    INFO(values.status().toString());
    REQUIRE(values.hasValue());
    REQUIRE(values->empty());

    REQUIRE(harness.driver.disconnect());
}

void readValuesCarryQualityAndTime(DriverHarness& harness) {
    if (!harness.driver.info().capabilities.poll) {
        return;
    }
    mustConnect(harness);

    const auto values = harness.driver.read(std::vector<NodeRef>{harness.writableNode()});
    REQUIRE(values.hasValue());
    REQUIRE(values->size() == 1);

    const VQT& sample = (*values)[0];
    REQUIRE_FALSE(sample.value.isNull());
    // A source timestamp is required: the historian keys on it, and a missing
    // one would collapse every sample of a tag onto the same instant.
    REQUIRE(sample.sourceTime.hasValue());
    REQUIRE(isKnownStatus(sample.quality));

    REQUIRE(harness.driver.disconnect());
}

// ---------------------------------------------------------------------------
// Write
// ---------------------------------------------------------------------------

void writeRoundTrips(DriverHarness& harness) {
    const auto caps = harness.driver.info().capabilities;
    if (!caps.write || !caps.poll) {
        return;
    }
    mustConnect(harness);

    const NodeRef target = harness.writableNode();
    const Variant written = harness.writableValue();

    const std::vector<WriteRequest> requests{WriteRequest{target, written}};
    const auto statuses = harness.driver.write(requests);
    INFO(statuses.status().toString());
    REQUIRE(statuses.hasValue());
    REQUIRE(statuses->size() == 1);
    INFO("write status: " << (*statuses)[0].toString());
    REQUIRE((*statuses)[0]);

    const auto values = harness.driver.read(std::vector<NodeRef>{target});
    REQUIRE(values.hasValue());
    REQUIRE(values->size() == 1);
    REQUIRE_FALSE(isBad((*values)[0].quality));
    REQUIRE((*values)[0].value == written);

    REQUIRE(harness.driver.disconnect());
}

void writeReportsPerRequestStatus(DriverHarness& harness) {
    if (!harness.driver.info().capabilities.write) {
        return;
    }
    mustConnect(harness);

    const NodeRef good = harness.writableNode();
    const NodeRef bad{"/not/a/real/node", 0};

    const std::vector<WriteRequest> requests{
        WriteRequest{good, harness.writableValue()},
        WriteRequest{bad, harness.writableValue()},
        WriteRequest{good, harness.writableValue()},
    };
    const auto statuses = harness.driver.write(requests);
    INFO(statuses.status().toString());
    REQUIRE(statuses.hasValue());
    REQUIRE(statuses->size() == requests.size());

    // A partial failure is the normal case for a batch of setpoints, and the
    // caller has to know which element failed to report it back to SAP.
    REQUIRE((*statuses)[0]);
    REQUIRE_FALSE((*statuses)[1]);
    REQUIRE((*statuses)[2]);

    if (harness.readOnlyNode) {
        const NodeRef readOnly = harness.readOnlyNode();
        if (!readOnly.address.empty()) {
            const std::vector<WriteRequest> toReadOnly{
                WriteRequest{readOnly, harness.writableValue()}};
            const auto refused = harness.driver.write(toReadOnly);
            REQUIRE(refused.hasValue());
            REQUIRE(refused->size() == 1);
            INFO("write to a read-only node reported: " << (*refused)[0].toString());
            REQUIRE_FALSE((*refused)[0]);
        }
    }

    REQUIRE(harness.driver.disconnect());
}

void writeOfWrongTypeIsRefused(DriverHarness& harness) {
    if (!harness.driver.info().capabilities.write) {
        return;
    }
    mustConnect(harness);

    const NodeRef target = harness.writableNode();
    const Variant correct = harness.writableValue();

    // A type the node cannot hold. Chosen opposite the harness's own value so
    // this works whatever the node's real type is.
    const Variant wrong = correct.type() == DataType::String
                              ? Variant::fromDouble(1.0)
                              : Variant::fromString("definitely not a number");

    const std::vector<WriteRequest> requests{WriteRequest{target, wrong}};
    const auto statuses = harness.driver.write(requests);
    REQUIRE(statuses.hasValue());
    REQUIRE(statuses->size() == 1);
    INFO("a wrong-typed write reported: " << (*statuses)[0].toString());
    REQUIRE_FALSE((*statuses)[0]);

    // And the real value survived: a refused write must not have half-applied.
    if (harness.driver.info().capabilities.poll) {
        const auto values = harness.driver.read(std::vector<NodeRef>{target});
        REQUIRE(values.hasValue());
        REQUIRE((*values)[0].value.type() == correct.type());
    }

    REQUIRE(harness.driver.disconnect());
}

// ---------------------------------------------------------------------------
// Subscribe
// ---------------------------------------------------------------------------

void subscribeDeliversValues(DriverHarness& harness) {
    if (!harness.driver.info().capabilities.subscribe) {
        return;
    }
    mustConnect(harness);

    const NodeRef target = harness.writableNode();
    Collector collector;

    SubscribeOptions options;
    options.reportInitialValue = true;
    const auto status = harness.driver.subscribe(std::vector<NodeRef>{target}, options,
                                                 collector.callback());
    INFO(status.toString());
    REQUIRE(status);

    // An initial value is required when asked for: without it a newly started
    // Connector shows every tag as having no value until the first change,
    // which on a stable process can be hours.
    REQUIRE(collector.count() >= 1);

    collector.reset();
    harness.advance();
    REQUIRE(collector.count() >= 1);

    const auto addresses = collector.addresses();
    for (const auto& address : addresses) {
        INFO("delivered an address that was not subscribed: " << address);
        REQUIRE(address == target.address);
    }
    for (const auto& value : collector.values()) {
        REQUIRE(value.sourceTime.hasValue());
        REQUIRE(isKnownStatus(value.quality));
    }

    REQUIRE(harness.driver.unsubscribeAll());
    REQUIRE(harness.driver.disconnect());
}

void resubscribeReplacesTheNodeSet(DriverHarness& harness) {
    const auto caps = harness.driver.info().capabilities;
    if (!caps.subscribe || !caps.browse) {
        return;
    }
    mustConnect(harness);

    const auto found = walk(harness.driver, harness.browseRoot());
    if (found.values.size() < 2) {
        REQUIRE(harness.driver.disconnect());
        return;
    }
    const NodeRef first = found.values[0].node;
    const NodeRef second = found.values[1].node;

    Collector collector;
    SubscribeOptions options;
    options.reportInitialValue = false;

    REQUIRE(harness.driver.subscribe(std::vector<NodeRef>{first}, options,
                                     collector.callback()));
    REQUIRE(harness.driver.subscribe(std::vector<NodeRef>{second}, options,
                                     collector.callback()));

    collector.reset();
    harness.advance();

    // Only the second node may be delivered. A driver that unioned the two
    // subscriptions would keep publishing tags the operator just removed, and
    // the archive would keep growing after the config said to stop.
    for (const auto& address : collector.addresses()) {
        INFO("still delivering a replaced node: " << address);
        REQUIRE(address == second.address);
    }

    REQUIRE(harness.driver.unsubscribeAll());
    REQUIRE(harness.driver.disconnect());
}

void unsubscribeStopsDelivery(DriverHarness& harness) {
    if (!harness.driver.info().capabilities.subscribe) {
        return;
    }
    mustConnect(harness);

    Collector collector;
    REQUIRE(harness.driver.subscribe(std::vector<NodeRef>{harness.writableNode()},
                                     SubscribeOptions{}, collector.callback()));
    harness.advance();

    REQUIRE(harness.driver.unsubscribeAll());
    collector.reset();
    harness.advance();
    harness.advance();

    // Not a nicety: the callback holds a reference to a Connector worker, so a
    // value arriving after teardown is a use-after-free.
    REQUIRE(collector.count() == 0);

    // Idempotent, because teardown paths run more than once.
    REQUIRE(harness.driver.unsubscribeAll());
    REQUIRE(harness.driver.disconnect());
}

void disconnectWhileSubscribedIsClean(DriverHarness& harness) {
    if (!harness.driver.info().capabilities.subscribe) {
        return;
    }
    mustConnect(harness);

    Collector collector;
    REQUIRE(harness.driver.subscribe(std::vector<NodeRef>{harness.writableNode()},
                                     SubscribeOptions{}, collector.callback()));
    harness.advance();

    // Disconnect without unsubscribing first - which is what happens when a
    // Connector shuts down, or when the operator deletes a datasource.
    REQUIRE(harness.driver.disconnect());
    REQUIRE(harness.driver.state() == ConnectionState::Disconnected);

    collector.reset();
    harness.advance();
    REQUIRE(collector.count() == 0);
}

// ---------------------------------------------------------------------------
// Failure behaviour
// ---------------------------------------------------------------------------

void failuresAreReportedNotThrown(DriverHarness& harness) {
    // Every operation, on an unconnected driver, with deliberately hostile
    // arguments. Nothing may throw: across the C ABI an exception is undefined
    // behaviour, and in-process it kills a Connector worker thread and takes
    // the other forty devices on that Connector with it.
    const auto caps = harness.driver.info().capabilities;
    const NodeRef absurd{std::string(4096, 'x'), 0};

    REQUIRE_NOTHROW([&] {
        static_cast<void>(harness.driver.state());
        static_cast<void>(harness.driver.info());
        static_cast<void>(harness.driver.disconnect());
        static_cast<void>(harness.driver.unsubscribeAll());
    }());

    REQUIRE_NOTHROW([&] {
        if (caps.browse) {
            static_cast<void>(harness.driver.browse(absurd, std::string(1024, 'c')));
        }
        if (caps.poll) {
            static_cast<void>(harness.driver.read(std::vector<NodeRef>{absurd}));
        }
        if (caps.write) {
            static_cast<void>(harness.driver.write(
                std::vector<WriteRequest>{WriteRequest{absurd, Variant{}}}));
        }
    }());

    // And the same once connected, where a driver is actually touching its
    // protocol stack.
    mustConnect(harness);
    REQUIRE_NOTHROW([&] {
        if (caps.poll) {
            static_cast<void>(harness.driver.read(std::vector<NodeRef>{absurd}));
        }
        if (caps.write) {
            // A null value is the one every stack forgets to check.
            static_cast<void>(harness.driver.write(std::vector<WriteRequest>{
                WriteRequest{harness.writableNode(), Variant{}}}));
        }
        if (caps.browse) {
            static_cast<void>(harness.driver.browse(absurd, {}));
        }
    }());
    REQUIRE(harness.driver.state() != ConnectionState::Disconnected);
    REQUIRE(harness.driver.disconnect());
}

// ---------------------------------------------------------------------------

void serviceIsSafeInEveryState(DriverHarness& harness) {
    auto& driver = harness.driver;

    // Before any connect. A Connector's worker loop reaches service() on its
    // first iteration whether or not the device answered, so this is the
    // ordinary case rather than an edge one.
    REQUIRE_NOTHROW(static_cast<void>(driver.service(std::chrono::milliseconds{5})));

    mustConnect(harness);
    for (int i = 0; i < 10; ++i) {
        // Repeatedly, because the host calls this tens of times a second for
        // the life of the datasource: anything allocated per call and not
        // released is a leak measured in hours.
        REQUIRE_NOTHROW(static_cast<void>(driver.service(std::chrono::milliseconds{5})));
    }

    // While subscribed, which is when a real asynchronous driver does its work
    // here and may deliver values from inside the call.
    if (driver.info().capabilities.subscribe) {
        const auto page = driver.browse(harness.browseRoot(), driver::BrowseCursor{});
        if (page) {
            std::vector<driver::NodeRef> nodes;
            for (const auto& entry : page->entries) {
                if (entry.isValue) {
                    nodes.push_back(entry.node);
                }
            }
            if (!nodes.empty()) {
                Collector collector;
                REQUIRE(driver.subscribe(nodes, driver::SubscribeOptions{},
                                         collector.callback()));
                for (int i = 0; i < 10; ++i) {
                    REQUIRE_NOTHROW(
                        static_cast<void>(driver.service(std::chrono::milliseconds{5})));
                }
                REQUIRE(driver.unsubscribeAll());
            }
        }
    }

    REQUIRE(driver.disconnect());

    // And after. A worker that is reconnecting calls this between attempts.
    REQUIRE_NOTHROW(static_cast<void>(driver.service(std::chrono::milliseconds{5})));
}

std::vector<NamedCheck> allChecks() {
    return {
        {"info is well formed", &infoIsWellFormed},
        {"connect reaches connected", &connectReachesConnected},
        {"connect and disconnect are idempotent", &connectAndDisconnectAreIdempotent},
        {"operations refuse before connect", &operationsRefuseBeforeConnect},
        {"reconnect works", &reconnectWorks},
        {"declared capabilities match behaviour", &declaredCapabilitiesMatchBehaviour},
        {"browse returns usable nodes", &browseReturnsUsableNodes},
        {"browse paging terminates", &browsePagingTerminates},
        {"recursive browse terminates", &recursiveBrowseTerminates},
        {"malformed browse cursor is refused", &malformedBrowseCursorIsRefused},
        {"read returns one value per node in order", &readReturnsOneValuePerNodeInOrder},
        {"read of unknown node is bad quality not failure",
         &readOfUnknownNodeIsBadQualityNotFailure},
        {"read of nothing succeeds", &readOfNothingSucceeds},
        {"read values carry quality and time", &readValuesCarryQualityAndTime},
        {"write round trips", &writeRoundTrips},
        {"write reports per request status", &writeReportsPerRequestStatus},
        {"write of wrong type is refused", &writeOfWrongTypeIsRefused},
        {"subscribe delivers values", &subscribeDeliversValues},
        {"resubscribe replaces the node set", &resubscribeReplacesTheNodeSet},
        {"unsubscribe stops delivery", &unsubscribeStopsDelivery},
        {"disconnect while subscribed is clean", &disconnectWhileSubscribedIsClean},
        {"failures are reported not thrown", &failuresAreReportedNotThrown},
        {"service is safe in every state", &serviceIsSafeInEveryState},
    };
}

}  // namespace otgate::test::contract
