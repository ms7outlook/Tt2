#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

#include "otgate/model/object.hpp"
#include "otgate/model/object_path.hpp"
#include "otgate/model/vqt.hpp"

using namespace std::chrono_literals;
using otgate::canContain;
using otgate::DataType;
using otgate::Object;
using otgate::ObjectId;
using otgate::ObjectKind;
using otgate::ObjectPath;
using otgate::ObjectState;
using otgate::StatusCode;
using otgate::Timestamp;
using otgate::Variant;
using otgate::VQT;

// ---------------------------------------------------------------------------
// ObjectPath
// ---------------------------------------------------------------------------

TEST_CASE("a valid path parses into segments", "[path]") {
    const auto path = ObjectPath::parse("/System/Core/Connector1/PlantA/Temperature");
    REQUIRE(path.hasValue());
    REQUIRE(path->depth() == 5);
    REQUIRE(path->name() == "Temperature");
    REQUIRE(path->toString() == "/System/Core/Connector1/PlantA/Temperature");
}

TEST_CASE("the root is '/' and has no name", "[path]") {
    const auto root = ObjectPath::parse("/");
    REQUIRE(root.hasValue());
    REQUIRE(root->isRoot());
    REQUIRE(root->depth() == 0);
    REQUIRE(root->name().empty());
    REQUIRE(root->toString() == "/");
    REQUIRE(*root == ObjectPath::root());
}

TEST_CASE("paths must be absolute", "[path]") {
    const auto relative = ObjectPath::parse("System/Core");
    REQUIRE_FALSE(relative.hasValue());
    REQUIRE(relative.code() == StatusCode::BadInvalidArgument);
}

TEST_CASE("empty segments are rejected", "[path]") {
    // "//" would otherwise produce a nameless object in the tree.
    REQUIRE_FALSE(ObjectPath::parse("/System//Core").hasValue());
    REQUIRE_FALSE(ObjectPath::parse("").hasValue());
}

TEST_CASE("a trailing separator is normalised away", "[path]") {
    // "/A/B/" and "/A/B" name the same object; rejecting the former only
    // annoys people typing paths into the CLI.
    const auto path = ObjectPath::parse("/System/Core/");
    REQUIRE(path.hasValue());
    REQUIRE(path->toString() == "/System/Core");
    REQUIRE(*path == *ObjectPath::parse("/System/Core"));
}

TEST_CASE("segments with spaces are accepted", "[path]") {
    // Real plants have tags called "Tank 3 Level" and renaming them is not an
    // option.
    const auto path = ObjectPath::parse("/Plant A/Tank 3 Level");
    REQUIRE(path.hasValue());
    REQUIRE(path->name() == "Tank 3 Level");
}

TEST_CASE("leading or trailing whitespace in a segment is rejected", "[path]") {
    // Two visually identical paths that differ by a trailing space become an
    // unfindable duplicate tag.
    REQUIRE_FALSE(ObjectPath::parse("/Plant/ Tank").hasValue());
    REQUIRE_FALSE(ObjectPath::parse("/Plant/Tank ").hasValue());
    REQUIRE_FALSE(ObjectPath::parse("/Plant/   ").hasValue());
}

TEST_CASE("control characters are rejected but UTF-8 is not", "[path]") {
    REQUIRE_FALSE(ObjectPath::parse("/Plant/Tank\x01Level").hasValue());
    REQUIRE_FALSE(ObjectPath::parse("/Plant/Tank\nLevel").hasValue());

    // Plants in Germany have tags with umlauts in them.
    const auto umlaut = ObjectPath::parse("/Anlage/Füllstand");
    REQUIRE(umlaut.hasValue());
    REQUIRE(umlaut->name() == "Füllstand");
}

TEST_CASE("'.' and '..' are reserved", "[path]") {
    // Accepting them would invite relative-path semantics this namespace does
    // not implement.
    REQUIRE_FALSE(ObjectPath::parse("/Plant/./Tank").hasValue());
    REQUIRE_FALSE(ObjectPath::parse("/Plant/../Tank").hasValue());
}

TEST_CASE("over-long segments and excessive depth are rejected", "[path]") {
    const std::string tooLong(ObjectPath::kMaxSegmentLength + 1, 'x');
    REQUIRE_FALSE(ObjectPath::parse("/" + tooLong).hasValue());

    std::string deep;
    for (std::size_t i = 0; i <= ObjectPath::kMaxDepth; ++i) {
        deep += "/a";
    }
    REQUIRE_FALSE(ObjectPath::parse(deep).hasValue());
}

TEST_CASE("parent walks up and stops at the root", "[path]") {
    const auto path = *ObjectPath::parse("/A/B/C");
    REQUIRE(path.parent().toString() == "/A/B");
    REQUIRE(path.parent().parent().toString() == "/A");
    REQUIRE(path.parent().parent().parent().isRoot());
    // The root's parent is the root, not an error.
    REQUIRE(ObjectPath::root().parent().isRoot());
}

TEST_CASE("child appends and validates", "[path]") {
    const auto parent = *ObjectPath::parse("/A/B");

    const auto child = parent.child("C");
    REQUIRE(child.hasValue());
    REQUIRE(child->toString() == "/A/B/C");

    REQUIRE_FALSE(parent.child("has/separator").hasValue());
    REQUIRE_FALSE(parent.child("").hasValue());
}

TEST_CASE("containment is segment-wise, not a string prefix", "[path]") {
    // THE important case. A string prefix check would say "/Plant" contains
    // "/PlantB", which would silently widen anything driven by subtree
    // matching - including a discovery auto-commit policy scoped to a subnet.
    const auto plant = *ObjectPath::parse("/Plant");
    const auto plantB = *ObjectPath::parse("/PlantB");
    const auto plantTank = *ObjectPath::parse("/Plant/Tank");

    REQUIRE_FALSE(plant.contains(plantB));
    REQUIRE(plant.contains(plantTank));
    REQUIRE(plant.contains(plant));  // reflexive
    REQUIRE_FALSE(plantTank.contains(plant));

    // The root contains everything.
    REQUIRE(ObjectPath::root().contains(plantB));
    REQUIRE(ObjectPath::root().contains(ObjectPath::root()));
}

TEST_CASE("paths sort so a parent precedes its children", "[path]") {
    const auto a = *ObjectPath::parse("/Plant");
    const auto b = *ObjectPath::parse("/Plant/Tank");
    const auto c = *ObjectPath::parse("/PlantB");

    REQUIRE(a < b);
    REQUIRE(b < c);  // "Plant" < "PlantB" segment-wise
}

TEST_CASE("fromSegments validates each segment", "[path]") {
    REQUIRE(ObjectPath::fromSegments({"A", "B"}).hasValue());
    REQUIRE_FALSE(ObjectPath::fromSegments({"A", "bad/segment"}).hasValue());
    REQUIRE_FALSE(ObjectPath::fromSegments({"A", ""}).hasValue());
}

// ---------------------------------------------------------------------------
// ObjectId
// ---------------------------------------------------------------------------

TEST_CASE("ObjectId zero means none", "[object]") {
    STATIC_REQUIRE_FALSE(ObjectId{}.isValid());
    STATIC_REQUIRE(ObjectId{1}.isValid());
    REQUIRE(ObjectId{}.toString() == "#none");
    REQUIRE(ObjectId{42}.toString() == "#42");
}

// ---------------------------------------------------------------------------
// ObjectKind
// ---------------------------------------------------------------------------

TEST_CASE("object kind names round-trip", "[object]") {
    for (const auto kind :
         {ObjectKind::Core, ObjectKind::Connector, ObjectKind::Relay, ObjectKind::Folder,
          ObjectKind::Datasource, ObjectKind::SourceItem, ObjectKind::HolderItem,
          ObjectKind::Variable, ObjectKind::TableHolder, ObjectKind::GenericItem,
          ObjectKind::ActionItem, ObjectKind::ReportItem, ObjectKind::SchedulerItem,
          ObjectKind::RedundantItem, ObjectKind::HistoryTransporter,
          ObjectKind::FeedbackItem}) {
        const auto name = otgate::objectKindName(kind);
        INFO("kind " << name);
        REQUIRE(name != "Unknown");
        REQUIRE(otgate::parseObjectKind(name) == kind);
    }
}

TEST_CASE("kind capability predicates", "[object]") {
    STATIC_REQUIRE(otgate::holdsValue(ObjectKind::SourceItem));
    STATIC_REQUIRE_FALSE(otgate::holdsValue(ObjectKind::Folder));
    STATIC_REQUIRE_FALSE(otgate::holdsValue(ObjectKind::Connector));

    STATIC_REQUIRE(otgate::isArchivable(ObjectKind::SourceItem));
    STATIC_REQUIRE(otgate::isArchivable(ObjectKind::Variable));
    // A FeedbackItem holds a value but is a write mechanism, not a measurement.
    STATIC_REQUIRE_FALSE(otgate::isArchivable(ObjectKind::FeedbackItem));

    STATIC_REQUIRE(otgate::runsScript(ObjectKind::ActionItem));
    STATIC_REQUIRE_FALSE(otgate::runsScript(ObjectKind::SourceItem));
}

TEST_CASE("structural containment rules", "[object]") {
    // These four are structural: violating them produces a tree the Core
    // cannot route through.
    REQUIRE(canContain(ObjectKind::Core, ObjectKind::Connector));
    REQUIRE_FALSE(canContain(ObjectKind::Folder, ObjectKind::Connector));

    REQUIRE(canContain(ObjectKind::Connector, ObjectKind::Datasource));
    REQUIRE_FALSE(canContain(ObjectKind::Core, ObjectKind::Datasource));

    REQUIRE(canContain(ObjectKind::Datasource, ObjectKind::SourceItem));
    REQUIRE_FALSE(canContain(ObjectKind::Core, ObjectKind::SourceItem));

    // Nothing nests under a leaf tag - it has one device address to resolve.
    REQUIRE_FALSE(canContain(ObjectKind::SourceItem, ObjectKind::Variable));
    REQUIRE_FALSE(canContain(ObjectKind::SourceItem, ObjectKind::Folder));
}

TEST_CASE("a browsed device hierarchy can use folders under a datasource", "[object]") {
    // OPC UA browse produces a nested tree; folders must be able to mirror it
    // without breaking SourceItem placement.
    REQUIRE(canContain(ObjectKind::Datasource, ObjectKind::Folder));
    REQUIRE(canContain(ObjectKind::Folder, ObjectKind::SourceItem));
}

// ---------------------------------------------------------------------------
// Object
// ---------------------------------------------------------------------------

namespace {

Object makeObject(ObjectKind kind, std::string_view path) {
    Object object;
    object.id = ObjectId{1};
    object.kind = kind;
    object.path = *ObjectPath::parse(path);
    return object;
}

}  // namespace

TEST_CASE("typed property access returns nullopt rather than a default", "[object]") {
    // A missing poll interval must not read as zero - that would turn a
    // misconfiguration into a busy loop against a PLC.
    auto object = makeObject(ObjectKind::Datasource, "/System/Core/C1/DS");
    REQUIRE_FALSE(object.intProperty("pollInterval").has_value());

    object.setProperty("pollInterval", Variant::fromInt32(1000));
    REQUIRE(object.intProperty("pollInterval") == 1000);
}

TEST_CASE("stringProperty requires a genuine string", "[object]") {
    // Stringifying a number here would let a mistyped property satisfy a
    // required-string check.
    auto object = makeObject(ObjectKind::Datasource, "/System/Core/C1/DS");
    object.setProperty("driver", Variant::fromInt32(42));
    REQUIRE_FALSE(object.stringProperty("driver").has_value());

    object.setProperty("driver", Variant::fromString("modbus"));
    REQUIRE(object.stringProperty("driver") == "modbus");
}

TEST_CASE("setProperty overwrites rather than duplicating", "[object]") {
    auto object = makeObject(ObjectKind::Variable, "/System/Core/V");
    object.setProperty("unit", Variant::fromString("degC"));
    object.setProperty("unit", Variant::fromString("K"));
    REQUIRE(object.properties.size() == 1);
    REQUIRE(object.stringProperty("unit") == "K");
}

TEST_CASE("validate enforces the parent rule", "[object]") {
    const auto datasource = makeObject(ObjectKind::Datasource, "/System/Core/C1/DS");

    const auto underCore = datasource.validate(ObjectKind::Core);
    REQUIRE_FALSE(underCore.isGood());
    REQUIRE(underCore.code() == StatusCode::BadInvalidArgument);
}

TEST_CASE("validate enforces required properties", "[object]") {
    auto datasource = makeObject(ObjectKind::Datasource, "/System/Core/C1/DS");

    // A Datasource with no driver id is not partially configured - it is an
    // object the Connector cannot act on at all.
    const auto missing = datasource.validate(ObjectKind::Connector);
    REQUIRE_FALSE(missing.isGood());
    REQUIRE(missing.code() == StatusCode::BadConfigurationError);
    REQUIRE(missing.detail().find("driver") != std::string_view::npos);

    datasource.setProperty("driver", Variant::fromString("modbus"));
    REQUIRE(datasource.validate(ObjectKind::Connector).isGood());
}

TEST_CASE("only Core and Relay may be parentless", "[object]") {
    REQUIRE(makeObject(ObjectKind::Core, "/System").validate(std::nullopt).isGood());

    auto relay = makeObject(ObjectKind::Relay, "/Relay1");
    relay.setProperty("hostname", Variant::fromString("relay.plant.local"));
    REQUIRE(relay.validate(std::nullopt).isGood());

    // Anything else without a parent is unreachable from the namespace.
    REQUIRE_FALSE(
        makeObject(ObjectKind::Variable, "/Orphan").validate(std::nullopt).isGood());
}

TEST_CASE("validate catches a property that outgrew its declared type", "[object]") {
    // Backstop for Variants built directly by a driver or a model import,
    // bypassing Variant::make().
    auto object = makeObject(ObjectKind::Variable, "/System/Core/V");
    object.setProperty("scale", Variant::fromInt64Array({1, 2, 9'999}, DataType::Byte));

    const auto status = object.validate(ObjectKind::Core);
    REQUIRE_FALSE(status.isGood());
    REQUIRE(status.code() == StatusCode::BadOutOfRange);
    REQUIRE(status.detail().find("scale") != std::string_view::npos);
}

TEST_CASE("object state names round-trip", "[object]") {
    for (const auto state :
         {ObjectState::Disabled, ObjectState::Initialising, ObjectState::Operational,
          ObjectState::Degraded, ObjectState::Faulted}) {
        REQUIRE(otgate::objectStateName(state) != "Unknown");
    }
}

// ---------------------------------------------------------------------------
// VQT
// ---------------------------------------------------------------------------

TEST_CASE("VQT::good stamps both times", "[vqt]") {
    const auto vqt = VQT::good(Variant::fromDouble(20.5));
    REQUIRE(vqt.isGood());
    REQUIRE(vqt.isUsable());
    REQUIRE(vqt.sourceTime.hasValue());
    REQUIRE(vqt.serverTime.hasValue());
    REQUIRE(vqt.value.asDouble() == 20.5);
}

TEST_CASE("VQT::bad carries no value", "[vqt]") {
    // A driver that could not read must not hand back a stale or zero value
    // that a consumer might act on.
    const auto vqt = VQT::bad(StatusCode::BadNotConnected);
    REQUIRE(vqt.isBad());
    REQUIRE_FALSE(vqt.isUsable());
    REQUIRE(vqt.value.isNull());
}

TEST_CASE("VQT::uncertain keeps the value but downgrades quality", "[vqt]") {
    // What a driver reports while reconnecting: the last known reading is still
    // the best information available.
    const auto vqt =
        VQT::uncertain(Variant::fromDouble(20.5), StatusCode::UncertainLastUsableValue);
    REQUIRE(vqt.isUncertain());
    REQUIRE(vqt.isUsable());
    REQUIRE(vqt.value.asDouble() == 20.5);
}

TEST_CASE("an explicit source timestamp is preserved", "[vqt]") {
    const auto deviceTime = Timestamp{1'765'432'100'000'000'000ns};
    const auto vqt = VQT::good(Variant::fromInt32(1), deviceTime);
    REQUIRE(vqt.sourceTime == deviceTime);
}

TEST_CASE("VQT equality ignores serverTime", "[vqt]") {
    // The same device reading re-delivered after a store-and-forward backfill
    // is the same fact. Comparing serverTime would make every backfilled sample
    // look distinct and defeat duplicate suppression.
    const auto deviceTime = Timestamp{1'000'000'000ns};

    VQT live{Variant::fromDouble(1.5), StatusCode::Good, deviceTime,
             Timestamp{2'000'000'000ns}};
    VQT backfilled{Variant::fromDouble(1.5), StatusCode::Good, deviceTime,
                   Timestamp{9'000'000'000ns}};

    REQUIRE(live == backfilled);
}

TEST_CASE("VQT equality distinguishes quality", "[vqt]") {
    const auto deviceTime = Timestamp{1'000'000'000ns};
    const VQT good{Variant::fromDouble(1.5), StatusCode::Good, deviceTime, deviceTime};
    const VQT uncertain{Variant::fromDouble(1.5), StatusCode::UncertainLastUsableValue,
                        deviceTime, deviceTime};
    REQUIRE_FALSE(good == uncertain);
}

TEST_CASE("observationLatency is zero when a stamp is missing", "[vqt]") {
    VQT partial;
    partial.sourceTime = Timestamp{1'000'000'000ns};
    REQUIRE(partial.observationLatency() == Timestamp::Duration::zero());

    VQT complete{Variant::fromInt32(1), StatusCode::Good, Timestamp{1'000'000'000ns},
                 Timestamp{1'050'000'000ns}};
    REQUIRE(complete.observationLatency() == 50ms);
}
