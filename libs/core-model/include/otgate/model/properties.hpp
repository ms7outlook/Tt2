// Property keys, in one place.
//
// Kind-specific configuration lives in Object::properties, a string-keyed map.
// That is the right trade for a model edited generically by the UI, by Lua, by
// discovery and by model import - but it means the key is a contract carried in
// a string literal, and a string literal repeated in several components is a
// typo waiting to happen.
//
// The Connector's own source put it plainly when these keys were first written
// there: the same key is written by the Core, the UI and discovery and read by
// the Connector, which is four places that have to agree, and a typo in any one
// of them produces a datasource that silently does nothing. Silently is the
// problem. A misspelled "pollIntervalMs" does not fail to compile, does not log,
// and does not fault the object - the poll interval simply reads as absent and
// the default applies, so the tag updates at the wrong rate and nothing
// anywhere says why.
//
// So the keys live here, in the one library every component already depends on,
// and each use site names the constant. A typo is then a compile error.

#ifndef OTGATE_MODEL_PROPERTIES_HPP
#define OTGATE_MODEL_PROPERTIES_HPP

#include <string_view>

namespace otgate::prop {

// --- Datasource ------------------------------------------------------------

/// Driver id, matched against what a Connector reports in Hello.
inline constexpr std::string_view kDriver = "driver";

/// Connection string, interpreted by the driver. "host:port", a serial device,
/// a URL - the Connector never parses it.
inline constexpr std::string_view kEndpoint = "endpoint";

/// How often to poll, when the driver cannot subscribe.
inline constexpr std::string_view kPollInterval = "pollIntervalMs";

/// Prefix for settings passed straight through to the driver. Anything the
/// Connector does not understand is the driver's business, which is what lets a
/// new driver gain a setting without the Connector being taught about it.
inline constexpr std::string_view kDriverSettingPrefix = "driver.";

// --- SourceItem ------------------------------------------------------------

/// The device address, in whatever form the driver's protocol uses.
inline constexpr std::string_view kAddress = "address";

/// Subscription deadband, applied at the driver where the protocol supports it.
/// Distinct from the archive deadband below: this one decides what crosses the
/// wire, that one decides what is stored.
inline constexpr std::string_view kDeadbandAbsolute = "deadbandAbsolute";

// --- Any object ------------------------------------------------------------

/// Default true. A disabled object is configured but deliberately not running,
/// which is why it is a property rather than a deletion.
inline constexpr std::string_view kEnabled = "enabled";

// --- Archiving, read by the Core ------------------------------------------
//
// Exception reporting is OPT-IN. The default is to archive every value a driver
// reports, which is what "archive all tags in real time" asks for and is the
// only default that cannot silently lose data. A plant that cannot afford that
// turns it on per tag, knowing what it gives up.

/// Default true for an archivable kind. False stores nothing for this object,
/// while still serving its live value northbound.
inline constexpr std::string_view kArchive = "archive";

/// "none" (default), "absolute" or "percent".
inline constexpr std::string_view kArchiveDeadbandMode = "archiveDeadbandMode";

/// The deadband itself: engineering units for absolute, percent of the previous
/// value for percent.
inline constexpr std::string_view kArchiveDeadband = "archiveDeadband";

/// Store a sample regardless of deadband when this long has passed since the
/// last stored one. Zero disables the heartbeat.
///
/// Without it, a tag that sits flat for a week has one sample at the start of
/// the week, and any aggregate over a window inside that week has no sample to
/// work from. The heartbeat is what keeps a deadbanded series answerable.
inline constexpr std::string_view kArchiveMaxInterval = "archiveMaxIntervalMs";

// --- Connector and Relay ---------------------------------------------------

/// Host the Core dials to reach this Connector.
///
/// REQUIRED on a Connector and a Relay - Object::validate refuses one without
/// it, because a Connector the Core cannot address is a Connector that will
/// never do anything, and failing at create() is far easier to diagnose than a
/// link that silently never comes up.
inline constexpr std::string_view kHostname = "hostname";

/// Port the Connector listens on. Optional; defaults to 6510.
inline constexpr std::string_view kPort = "port";

// --- Other kinds' required properties --------------------------------------
//
// Named here so requiredProperties() in object.cpp and every writer of the
// model refer to one constant rather than to matching string literals.

inline constexpr std::string_view kScript = "script";    ///< Action/ReportItem
inline constexpr std::string_view kSources = "sources";  ///< RedundantItem
inline constexpr std::string_view kTarget = "target";    ///< FeedbackItem
inline constexpr std::string_view kSource = "source";    ///< HistoryTransporter

}  // namespace otgate::prop

#endif  // OTGATE_MODEL_PROPERTIES_HPP
