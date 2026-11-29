// The room router: the framework capability behind `ndmspc-server --rooms true`.
//
// NRoomRouter.h says what it is and what it guarantees; this file is its implementation. The
// helpers below stay file-local - the router is one object per process, reached through
// NRoomRouter::Instance() by the actions it registers into gNdmspcHttpHandlers.

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "ndmspc/http/NHttpServer.h"
#include "ndmspc/http/NRouteContext.h"
#include "ndmspc/http/NHttpRequest.h"
#include "ndmspc/http/NRoomSession.h"
#include "ndmspc/core/NLogger.h"
#include "ndmspc/ndmspc.h"

#include "NRoomRouter.h"

namespace Ndmspc {

/**
 * @brief The label every object the router creates carries.
 *
 * It is how rooms are read back (Adopt) and the router's ownership test: only objects carrying it
 * are ever patched or deleted, so a room name that something else already holds (the router's own
 * entry Service above all) is reported as a conflict instead of being overwritten.
 */
static const char kNRoomLabel[] = "ndmspc.io/room";

// ===========================================================================
//  Kubernetes API access
// ===========================================================================

NHttpResponse NRoomRouter::Request(const std::string & method, const std::string & path, const std::string & body,
                                   const std::string & contentType)
{
  return fCluster->Request(method, path, body, contentType);
}

// ===========================================================================
//  Configuration
// ===========================================================================

// ===========================================================================
//  Configuration
// ===========================================================================

/**
 * @brief Reads an environment variable, falling back when it is unset or empty.
 * @param name Variable name.
 * @param fallback Value returned when the variable is unset or empty.
 * @return The variable's value, or fallback.
 */
static std::string NRoomEnv(const char * name, const std::string & fallback)
{
  const char * value = std::getenv(name);
  return (value != nullptr && *value != '\0') ? std::string(value) : fallback;
}

/**
 * @brief A name for this router process, reported by room/list as `instance`.
 *
 * A view compares the name on a push with the one on its polls: a socket can outlive the rollout that
 * replaced its router, and the old process keeps pushing the registry it froze when the route moved.
 * The random suffix separates a restarted process (with an empty registry) from the one it replaced,
 * which a hostname alone cannot.
 */
static std::string NRoomInstanceId()
{
  std::random_device device;
  std::ostringstream id;
  id << std::hex << device() << device();
  return NRoomEnv("HOSTNAME", "router") + "-" + id.str();
}

/**
 * @brief Splits a comma-separated list, dropping empty entries and surrounding space.
 * @param text The list, e.g. "alice@example.com, bob".
 * @return The entries, in the order they were written.
 */
static std::vector<std::string> NRoomList(const std::string & text)
{
  std::vector<std::string> items;
  std::string              current;
  for (char c : text + ",") {
    if (c != ',') {
      current.push_back(c);
      continue;
    }
    const auto first = current.find_first_not_of(" \t");
    const auto last  = current.find_last_not_of(" \t");
    if (first != std::string::npos) items.push_back(current.substr(first, last - first + 1));
    current.clear();
  }
  return items;
}

// Parses "1/0", "true/false", "yes/no" and "on/off"; anything else keeps the fallback.
bool NRoomConfig::ParseBool(const std::string & text, bool fallback)
{
  std::string value;
  value.reserve(text.size());
  for (char c : text) value.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  if (value == "1" || value == "true" || value == "yes" || value == "on") return true;
  if (value == "0" || value == "false" || value == "no" || value == "off") return false;
  return fallback;
}

// Parses "<n>[smhd]" into seconds (e.g. "1h" -> 3600).
long NRoomConfig::ParseDuration(const std::string & text, long fallback)
{
  if (text.empty()) return fallback;
  char *     end   = nullptr;
  const long value = std::strtol(text.c_str(), &end, 10);
  if (end == nullptr || end == text.c_str()) return fallback;
  std::string unit(end);
  if (unit.empty() || unit == "s") return value;
  if (unit == "m") return value * 60;
  if (unit == "h") return value * 3600;
  if (unit == "d") return value * 86400;
  return fallback;
}

// Every knob the router reads, and the Kubernetes environment it needs to serve rooms.
NRoomConfig NRoomConfig::FromEnv()
{
  NRoomConfig c;
  c.ns              = NRoomEnv("NDMSPC_ROOM_NAMESPACE", "default");
  c.prefix          = NRoomEnv("NDMSPC_ROOM_PREFIX", "ndmspc-room-");
  c.param           = NRoomEnv("NDMSPC_ROOM_PARAM", "room");
  c.skeleton        = NRoomEnv("NDMSPC_ROOM_SKELETON", "ndmspc-room-skeleton");
  c.urlBase         = NRoomEnv("NDMSPC_ROOM_URL_BASE", "");
  c.idleTtlSec      = ParseDuration(NRoomEnv("NDMSPC_ROOM_IDLE_TTL", "24h"), 86400);
  c.readyTimeoutSec = ParseDuration(NRoomEnv("NDMSPC_ROOM_READY_TIMEOUT", "45s"), 45);
  c.pendingTtlSec   = ParseDuration(NRoomEnv("NDMSPC_ROOM_PENDING_TTL", "30m"), 1800);
  c.maxPreparing    = static_cast<int>(std::strtol(NRoomEnv("NDMSPC_ROOM_MAX_PREPARING", "4").c_str(), nullptr, 10));
  c.wakeProbe       = ParseBool(NRoomEnv("NDMSPC_ROOM_WAKE_PROBE", "true"), true);
  c.capacityCacheSec = ParseDuration(NRoomEnv("NDMSPC_ROOM_CAPACITY_TTL", "15s"), 15);
  c.autoUpdate      = ParseBool(NRoomEnv("NDMSPC_ROOM_AUTO_UPDATE", "false"), false);
  // Off by default, so a deployment opts in: a push costs one cluster read per distinct caller per tick
  // and holds the watcher's connection thread, so it is served only where somebody asked for it
  // (NDMSPC_ROOM_WATCH_INTERVAL=5s, say).
  c.watchIntervalSec = ParseDuration(NRoomEnv("NDMSPC_ROOM_WATCH_INTERVAL", "0"), 0);
  c.waitDefault     = ParseBool(NRoomEnv("NDMSPC_ROOM_WAIT", "true"), true);
  c.admins          = NRoomList(NRoomEnv("NDMSPC_ROOM_ADMINS", ""));
  const std::string host = NRoomEnv("KUBERNETES_SERVICE_HOST", "");
  const std::string port = NRoomEnv("KUBERNETES_SERVICE_PORT", "443");
  c.apiServer            = host.empty() ? std::string() : ("https://" + host + ":" + port);
  c.tokenFile = NRoomEnv("NDMSPC_ROOM_TOKEN_FILE", "/var/run/secrets/kubernetes.io/serviceaccount/token");
  c.caFile    = NRoomEnv("NDMSPC_ROOM_CA_FILE", "/var/run/secrets/kubernetes.io/serviceaccount/ca.crt");
  return c;
}

// The router's configuration: read once, from the environment.
// ===========================================================================
//  Room registry
// ===========================================================================


/// @brief The current time in epoch seconds (how every room time is recorded).
static long NdmspcRoomNow()
{
  return static_cast<long>(
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
          .count());
}

/// @brief The current time in epoch milliseconds, for the TTLs that are compared rather than shown.
///
/// Whole seconds truncate: a wait stamped at x.99 and read at x+1.01 is 20ms old but computes as
/// `1 - 0 = 1`, so a room with a 1s pending TTL is expired the instant it starts waiting. The same
/// truncation is why WaitReady measures its own deadline in milliseconds (see there). Epoch seconds
/// stay what a room's times are *reported* in; this is only for deciding whether a TTL has passed.
static long NdmspcRoomNowMs()
{
  return static_cast<long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
          .count());
}

/// @brief A duration in seconds as the shortest phrase that reads naturally ("45s", "30m", "2h", "1d").
static std::string NdmspcRoomDuration(long seconds)
{
  if (seconds >= 86400 && seconds % 86400 == 0) return std::to_string(seconds / 86400) + "d";
  if (seconds >= 3600 && seconds % 3600 == 0) return std::to_string(seconds / 3600) + "h";
  if (seconds >= 60 && seconds % 60 == 0) return std::to_string(seconds / 60) + "m";
  return std::to_string(seconds) + "s";
}

/// @brief This build's version, as the usage rows record it.
static std::string NdmspcServerVersion()
{
  return std::string(NDMSPC_VERSION) + "-" + NDMSPC_VERSION_RELEASE;
}

/**
 * @brief Reads an integer member of a JSON object, falling back when it is absent or not an integer.
 * @param object Object to read from.
 * @param key Member name.
 * @param fallback Value returned when the member is absent or not an integer.
 * @return The member's value, or fallback.
 */
static int NdmspcRoomInt(const json & object, const char * key, int fallback = 0)
{
  if (!object.is_object() || !object.contains(key) || !object[key].is_number_integer()) return fallback;
  return object[key].get<int>();
}

/**
 * @brief Reads a member of a JSON object, falling back when it is absent.
 * @param object Object to read from.
 * @param key Member name.
 * @param fallback Value returned when the member is absent.
 * @return The member's value, or fallback.
 */
static json NdmspcRoomMember(const json & object, const char * key, const json & fallback = json())
{
  if (!object.is_object() || !object.contains(key)) return fallback;
  return object[key];
}

/**
 * @brief The first container's image in a Knative Service spec (a skeleton's `serviceSpec`, or a
 *        room's own `spec` - both carry the container list the same way).
 * @param spec The Service spec to read.
 * @return The image, or "" when it names none.
 */
static std::string NdmspcFirstImage(const json & spec)
{
  const json containers = spec.value("template", json::object())
                              .value("spec", json::object())
                              .value("containers", json::array());
  if (!containers.is_array() || containers.empty()) return std::string();
  return containers[0].value("image", std::string());
}

/**
 * @brief The container image a room skeleton says a room runs.
 *
 * A skeleton without one (an older deployment, or a test's empty skeleton) has no answer, and that is
 * what turns the recreate-idle-rooms-on-upgrade behaviour off: with nothing to compare against, the
 * router leaves every room on the image it already has.
 *
 * @param skeleton The room skeleton JSON.
 * @return The skeleton's first container image, or "" when it names none.
 */
static std::string NdmspcRoomImage(const json & skeleton)
{
  return NdmspcFirstImage(skeleton.value("serviceSpec", json::object()));
}

/**
 * @brief The tag of a container image reference: the part after its last ':', or "latest".
 *
 * A registry host may carry a port (`localhost:5001/x`), so a ':' before the last '/' belongs to the
 * host and not to a tag - the reference has none, which Docker reads as `latest` and so does this.
 *
 * @param image A container image reference.
 * @return Its tag (never empty).
 */
static std::string NdmspcImageTag(const std::string & image)
{
  const auto colon = image.rfind(':');
  const auto slash = image.rfind('/');
  if (colon == std::string::npos || (slash != std::string::npos && colon < slash)) return "latest";
  return image.substr(colon + 1);
}

// An image reference with its tag replaced (or added): "repo:old" + "new" -> "repo:new". The tag is
// the ':' after the last '/', so a registry host with a port keeps its port (see NdmspcImageTag).
std::string NRoomRouter::WithTag(const std::string & image, const std::string & tag)
{
  const auto colon = image.rfind(':');
  const auto slash = image.rfind('/');
  if (colon != std::string::npos && (slash == std::string::npos || colon > slash)) {
    return image.substr(0, colon) + ":" + tag;
  }
  return image + ":" + tag;
}

// The image tags a room may be upgraded or reverted to: the tag the deployment is on now, then whatever
// the skeleton advertises (`ndmspc_room_image_tags` in the devops role, e.g. "v1.4.0", "v1.3.2"). The
// list is exhaustive on purpose - the router does not discover tags from its own Knative revisions, so a
// deployment decides the whole history it offers, and that history does not grow with every deploy.
json NRoomRouter::ImageTags(const json & skeleton)
{
  json tags = json::array();
  auto has  = [&tags](const std::string & tag) {
    for (const auto & entry : tags) {
      if (entry.is_string() && entry.get<std::string>() == tag) return true;
    }
    return false;
  };
  auto add = [&tags, &has](const std::string & tag) {
    if (!tag.empty() && !has(tag)) tags.push_back(tag);
  };

  // The skeleton's own tag first: it is the deployment's current image, which is what an update targets.
  const std::string image = NdmspcRoomImage(skeleton);
  if (!image.empty()) add(NdmspcImageTag(image));
  // Then the tags the deployment lists: what a room can be moved back along.
  const json advertised = skeleton.value("imageTags", json::array());
  if (advertised.is_array()) {
    for (const auto & entry : advertised) {
      if (entry.is_string()) add(entry.get<std::string>());
    }
  }
  return tags;
}

// ===========================================================================
//  Small helpers
// ===========================================================================

std::string NRoomRouter::UrlDecode(const std::string & in)
{
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    const char c = in[i];
    if (c == '+') {
      out.push_back(' ');
      continue;
    }
    if (c == '%' && i + 2 < in.size()) {
      const std::string hex = in.substr(i + 1, 2);
      char *            end = nullptr;
      const long        v   = std::strtol(hex.c_str(), &end, 16);
      if (end != nullptr && *end == '\0') {
        out.push_back(static_cast<char>(v));
        i += 2;
        continue;
      }
    }
    out.push_back(c);
  }
  return out;
}

std::map<std::string, std::string> NRoomRouter::ParseQuery(const std::string & query)
{
  std::map<std::string, std::string> params;
  std::stringstream                  ss(query);
  std::string                        pair;
  while (std::getline(ss, pair, '&')) {
    if (pair.empty()) continue;
    const auto eq  = pair.find('=');
    const auto key = (eq == std::string::npos) ? pair : pair.substr(0, eq);
    const auto val = (eq == std::string::npos) ? std::string() : pair.substr(eq + 1);
    params[NRoomRouter::UrlDecode(key)] = NRoomRouter::UrlDecode(val);
  }
  return params;
}

// Maps an arbitrary room id onto a DNS-1123 label (lowercase alphanumerics and
// dashes). Falls back to a stable hash when nothing usable is left.
std::string NRoomRouter::Slug(const std::string & value, size_t maxLen)
{
  std::string slug;
  bool        lastDash = false;
  for (char c : value) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (std::isalnum(uc)) {
      slug.push_back(static_cast<char>(std::tolower(uc)));
      lastDash = false;
    }
    else if (!slug.empty() && !lastDash) {
      slug.push_back('-');
      lastDash = true;
    }
  }
  while (!slug.empty() && slug.back() == '-') slug.pop_back();
  if (slug.size() > maxLen) slug.resize(maxLen);
  while (!slug.empty() && slug.back() == '-') slug.pop_back();
  if (slug.empty()) {
    unsigned long long hash = 1469598103934665603ULL;
    for (char c : value) {
      hash ^= static_cast<unsigned char>(c);
      hash *= 1099511628211ULL;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "r%016llx", hash);
    slug = buf;
    if (slug.size() > maxLen) slug.resize(maxLen);
  }
  return slug;
}

std::string NRoomRouter::RoomName(const NRoomConfig & cfg, const std::string & value)
{
  const size_t maxSlug = (cfg.prefix.size() < 63) ? (63 - cfg.prefix.size()) : 1;
  return cfg.prefix + NRoomRouter::Slug(value, maxSlug);
}

bool NRoomRouter::HasRoomLabel(const json & object)
{
  if (!object.is_object()) return false;
  const json labels = object.value("metadata", json::object()).value("labels", json::object());
  return labels.is_object() && labels.contains(kNRoomLabel);
}

// The URL a client is handed for a room: the external base, the room parameter and, when it has
// one, the access token that lets it in.
std::string NRoomRouter::ClientUrl(const NRoomConfig & cfg, const std::string & value, const std::string & token)
{
  std::string url =
      cfg.urlBase.empty() ? ("?" + cfg.param + "=" + value) : (cfg.urlBase + "/?" + cfg.param + "=" + value);
  if (!token.empty()) url += "&" + std::string(kAccessParam) + "=" + token;
  return url;
}

// A fresh room access token: 128 bits of entropy, hex, short enough to sit in a link. A room is the
// only thing it guards and lives for hours, so there is no rotation and no secret store.
std::string NRoomRouter::NewRoomToken()
{
  static const char digits[] = "0123456789abcdef";
  std::random_device random;
  std::string        token(32, '0');
  for (auto & character : token) character = digits[random() & 0x0f];
  return token;
}

// The tokens as they travel: into the room through its environment, back to clients in payloads,
// and onto the room's own Service so that a router restart does not lose them.
json NRoomRouter::AccessJson(const std::string & tokenRw, const std::string & tokenRo)
{
  json access = json::object();
  if (!tokenRw.empty()) access["rw"] = tokenRw;
  if (!tokenRo.empty()) access["ro"] = tokenRo;
  return access;
}

// What a room's Service declares its container may use: the cpu and memory of its requests and
// limits, spelled exactly as Kubernetes holds them ("500m", "2", "512Mi"). The skeleton the router
// stamped onto the Service is the only source, so a room that declares nothing answers an empty
// object and its payload carries no `resources` at all. Nothing here reports *use*: that needs the
// cluster's metrics API, and a scaled-to-zero room has no pod to measure anyway.
json NRoomRouter::ServiceResources(const json & service)
{
  json out = json::object();
  if (!service.is_object()) return out;

  const json spec       = service.value("spec", json::object());
  const json tmpl       = spec.is_object() ? spec.value("template", json::object()) : json::object();
  const json podSpec    = tmpl.is_object() ? tmpl.value("spec", json::object()) : json::object();
  const json containers = podSpec.is_object() ? podSpec.value("containers", json::array()) : json::array();
  if (!containers.is_array() || containers.empty() || !containers.at(0).is_object()) return out;

  const json resources = containers.at(0).value("resources", json::object());
  if (!resources.is_object()) return out;

  for (const char * key : {"requests", "limits"}) {
    const json declared = resources.value(key, json::object());
    if (!declared.is_object()) continue;

    json entry = json::object();
    for (const char * field : {"cpu", "memory"}) {
      if (declared.contains(field)) entry[field] = declared[field];
    }
    if (!entry.empty()) out[key] = entry;
  }

  return out;
}

// The profiles a skeleton defines, and the names they answer to, as one message for the error.
namespace {
std::string KnownProfiles(const json & profiles)
{
  std::string list;
  for (auto it = profiles.begin(); it != profiles.end(); ++it) {
    if (!list.empty()) list += ", ";
    list += it.key();
  }
  return list;
}
} // namespace

// Which profile a room is created with: the one this open asked for, or the skeleton's default.
//
// The names are the deployment's - the router never knows what "small" means - so this only decides
// *which* one, and `ProfileResources` says what it is worth. A skeleton that defines no profiles at
// all answers an empty name and no error: that is a deployment which offers no sizes, and rooms are
// then whatever their own spec declares (what every room was before profiles existed).
std::string NRoomRouter::ProfileName(const json & skeleton, const std::string & requested, std::string & error)
{
  const json profiles = skeleton.value("profiles", json::object());
  if (!profiles.is_object() || profiles.empty()) return std::string();

  std::string name = requested;
  if (name.empty()) name = skeleton.value("defaultProfile", std::string());
  if (name.empty()) {
    error = "the room skeleton defines profiles but no defaultProfile to fall back on";
    return std::string();
  }
  if (!profiles.contains(name) || !profiles[name].is_object()) {
    error = "unknown room profile '" + name + "' (this deployment offers: " + KnownProfiles(profiles) + ")";
    return std::string();
  }
  return name;
}

// What a profile allows a room to use, from the skeleton.
json NRoomRouter::ProfileResources(const json & skeleton, const std::string & name, std::string & error)
{
  if (name.empty()) return json::object();

  const json profiles = skeleton.value("profiles", json::object());
  if (!profiles.is_object() || !profiles.contains(name) || !profiles[name].is_object()) {
    error = "unknown room profile '" + name + "' (this deployment offers: " + KnownProfiles(profiles) + ")";
    return json::object();
  }

  const json resources = profiles[name].value("resources", json::object());
  if (!resources.is_object() || resources.empty()) {
    error = "room profile '" + name + "' declares no resources";
    return json::object();
  }
  return resources;
}

namespace {
// A Kubernetes quantity's number and its suffix ("250m", "1", "1.5Gi"), so both readers below start
// the same way: Kubernetes writes a decimal number followed by a unit, and nothing else. Junk leaves
// the suffix as it found it - which is why the callers can tell "no number" from "no unit".
double QuantityNumber(const std::string & quantity, std::string & suffix)
{
  suffix.clear();
  if (quantity.empty()) return 0;

  char *       end{nullptr};
  const double value = std::strtod(quantity.c_str(), &end);
  if (end == nullptr || end == quantity.c_str()) return 0; // no number at all
  suffix = end;
  return value;
}
} // namespace

// A Kubernetes CPU quantity in milli-cores (0 when it is not one).
long NRoomRouter::CpuMillis(const std::string & quantity)
{
  std::string  suffix;
  const double value = QuantityNumber(quantity, suffix);
  if (suffix.empty()) return static_cast<long>(value * 1000.0 + 0.5);   // plain cores: "1", "1.5"
  if (suffix == "m") return static_cast<long>(value + 0.5);             // milli-cores: "250m"
  if (suffix == "u") return static_cast<long>(value / 1000.0 + 0.5);    // micro-cores
  if (suffix == "n") return static_cast<long>(value / 1000000.0 + 0.5); // nano-cores
  return 0;
}

// A Kubernetes memory quantity in bytes (0 when it is not one).
long NRoomRouter::Bytes(const std::string & quantity)
{
  std::string  suffix;
  const double value = QuantityNumber(quantity, suffix);
  if (value <= 0) return 0;
  if (suffix.empty()) return static_cast<long>(value + 0.5); // plain bytes

  // The power-of-two suffixes and their decimal twins, exactly as Kubernetes defines them.
  const std::pair<const char *, double> suffixes[] = {{"Ki", 1024.0},
                                                      {"Mi", 1024.0 * 1024},
                                                      {"Gi", 1024.0 * 1024 * 1024},
                                                      {"Ti", 1024.0 * 1024 * 1024 * 1024},
                                                      {"Pi", 1024.0 * 1024 * 1024 * 1024 * 1024},
                                                      {"Ei", 1024.0 * 1024 * 1024 * 1024 * 1024 * 1024},
                                                      {"K", 1000.0},
                                                      {"k", 1000.0},
                                                      {"M", 1000.0 * 1000},
                                                      {"G", 1000.0 * 1000 * 1000},
                                                      {"T", 1000.0 * 1000 * 1000 * 1000},
                                                      {"P", 1000.0 * 1000 * 1000 * 1000 * 1000}};
  for (const auto & [name, factor] : suffixes) {
    if (suffix != name) continue;
    return static_cast<long>(value * factor + 0.5);
  }
  return 0;
}

// A Kubernetes timestamp (RFC 3339, seconds precision) as epoch seconds; 0 when it is not one.
//
// Kubernetes writes these itself and always in this shape ("2026-09-23T14:17:01Z"), so reading the
// fields positionally is enough - and portable, where strptime/timegm are libc extensions this
// project's strict -std=c++23 does not declare.
long NRoomRouter::Rfc3339(const std::string & value)
{
  int year{0}, month{0}, day{0}, hour{0}, minute{0}, second{0};
  if (std::sscanf(value.c_str(), "%4d-%2d-%2dT%2d:%2d:%2dZ", &year, &month, &day, &hour, &minute,
                  &second) != 6) {
    return 0;
  }

  const std::chrono::year_month_day date{std::chrono::year{year},
                                         std::chrono::month{static_cast<unsigned>(month)},
                                         std::chrono::day{static_cast<unsigned>(day)}};
  if (!date.ok() || hour > 23 || minute > 59 || second > 60) return 0;

  const std::chrono::sys_days days{date};
  const std::chrono::sys_seconds seconds = std::chrono::time_point_cast<std::chrono::seconds>(days) +
                                           std::chrono::hours{hour} + std::chrono::minutes{minute} +
                                           std::chrono::seconds{second};
  return static_cast<long>(seconds.time_since_epoch().count());
}

// Whether a container termination reason is a failure: a container that finished its work is not one,
// and neither is a pod that never said why.
bool NRoomRouter::FailedReason(const std::string & reason)
{
  return !reason.empty() && reason != "Completed";
}

namespace {
// The termination a container reports, wherever it reports it: `state` while it is still down,
// `lastState` once it has come back - and only in `state` does a killed container stay down. The
// restart count travels with it, since it belongs to the same story.
json ContainerTermination(const json & container, const char * where)
{
  json terminated = container.value(where, json::object()).value("terminated", json::object());
  if (terminated.is_object()) {
    terminated["restartCount"] = container.value("restartCount", 0);
  }
  return terminated;
}
} // namespace

// Why a pod's container last died: the newest failure among its containers.
json NRoomRouter::PodTermination(const json & pod)
{
  const json statuses = pod.value("status", json::object()).value("containerStatuses", json::array());
  if (!statuses.is_array()) return json::object();

  json newest;
  long newestAt = -1;
  for (const auto & container : statuses) {
    if (!container.is_object()) continue;
    for (const char * where : {"lastState", "state"}) {
      const json terminated = ContainerTermination(container, where);
      const std::string reason = terminated.value("reason", std::string());
      if (!NRoomRouter::FailedReason(reason)) continue;

      const long at = NRoomRouter::Rfc3339(terminated.value("finishedAt", std::string()));
      // A pod can hold the history of more than one container, and a roll can leave two pods around:
      // the newest death is the one worth reporting.
      if (at < newestAt) continue;
      newest   = json{{"reason", reason},
                      {"exitCode", terminated.value("exitCode", 0)},
                      {"at", at},
                      {"restarts", terminated.value("restartCount", 0)}};
      newestAt = at;
    }
  }
  return newest;
}

// Why a pod's container is down right now: a failure with no running container to explain it away.
json NRoomRouter::PodFailure(const json & pod)
{
  const json statuses = pod.value("status", json::object()).value("containerStatuses", json::array());
  if (!statuses.is_array()) return json::object();

  json failure;
  long failureAt = -1;
  for (const auto & container : statuses) {
    if (!container.is_object()) continue;
    const json state = container.value("state", json::object());
    // It is running: whatever it did before is history, not a failure in progress.
    if (state.is_object() && state.contains("running")) continue;

    for (const char * where : {"state", "lastState"}) {
      const json terminated = ContainerTermination(container, where);
      const std::string reason = terminated.value("reason", std::string());
      if (!NRoomRouter::FailedReason(reason)) continue;

      const long at = NRoomRouter::Rfc3339(terminated.value("finishedAt", std::string()));
      if (at < failureAt) continue;
      failure   = json{{"reason", reason},
                       {"exitCode", terminated.value("exitCode", 0)},
                       {"at", at},
                       {"restarts", terminated.value("restartCount", 0)}};
      failureAt = at;
      break; // `state` first: it is the more recent of the two when a container is down
    }
  }
  return failure;
}

// The sentence a client shows for a termination: what happened, in the room's own terms.
std::string NRoomRouter::TerminationMessage(const std::string & reason, int exitCode)
{
  if (reason == "OOMKilled") return "the room was killed for using more memory than its limit";
  if (reason == "Evicted") return "the room's pod was evicted (its node was under pressure)";
  if (reason == "ContainerStatusUnknown") return "the room's container went away with its node";
  if (reason == "Error") return "the room's process exited with code " + std::to_string(exitCode);
  return "the room's container stopped: " + reason;
}

// What a client shows about a room's death, or nothing at all when the room has not died.
json NRoomRouter::LastErrorJson(const std::string & reason, int exitCode, long at, int restarts)
{
  if (reason.empty()) return json::object();
  return json{{"reason", reason},
              {"exitCode", exitCode},
              {"at", at},
              {"restarts", restarts},
              {"message", NRoomRouter::TerminationMessage(reason, exitCode)}};
}

// Why a room's container last died, read under the registry lock.
json NRoomRouter::RoomLastError(const std::string & name) const
{
  std::lock_guard<std::mutex> lock(fMutex);
  const auto                  it = fRooms.find(name);
  if (it == fRooms.end()) return json::object();
  return NRoomRouter::LastErrorJson(it->second.lastReason, it->second.lastExit, it->second.lastAt,
                                    it->second.lastRestarts);
}

// The pods of one room, or every room's pods when the selector names no particular one.
std::string NRoomRouter::PodsPath(const std::string & labelSelector) const
{
  return "/api/v1/namespaces/" + fConfig.ns + "/pods?labelSelector=" + labelSelector;
}

// Remembers why a room's container died: in the registry, and on the room's Service.
//
// The registry is what makes it reportable while this process lives; the annotation is what makes it
// outlive the pod (a room that scales to zero takes its pod, and the pod's status with it). Neither
// is fatal when it fails: a room that cannot be annotated is still a room.
void NRoomRouter::NoteTermination(const std::string & name, const json & termination)
{
  if (!termination.is_object() || termination.empty()) return;

  const std::string reason = termination.value("reason", std::string());
  const long        at     = termination.value("at", 0L);
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(name);
    if (it == fRooms.end()) return;
    // An older death never replaces a newer one, and a death already recorded is not written again:
    // every room/list would otherwise patch the Service.
    if (it->second.lastAt > 0 && at > 0 && at < it->second.lastAt) return;
    if (it->second.lastReason == reason && it->second.lastAt == at) return;
    it->second.lastReason   = reason;
    it->second.lastExit     = termination.value("exitCode", 0);
    it->second.lastAt       = at;
    it->second.lastRestarts = termination.value("restarts", 0);
  }

  std::string error;
  if (!Annotate(name, kLastErrorAnnotation, termination.dump(), error)) {
    NLogWarning("[room] cannot record why %s died: %s", name.c_str(), error.c_str());
  }
}

// A room's profile, read under the registry lock.
std::string NRoomRouter::RoomProfile(const std::string & name) const
{
  std::lock_guard<std::mutex> lock(fMutex);
  const auto                  it = fRooms.find(name);
  return it == fRooms.end() ? std::string() : it->second.profile;
}

// Records the profile a room is created with, under the registry lock.
void NRoomRouter::SetProfile(const std::string & name, const std::string & profile)
{
  std::lock_guard<std::mutex> lock(fMutex);
  const auto                  it = fRooms.find(name);
  if (it != fRooms.end()) it->second.profile = profile;
}

// Records whether a room follows the deployment's image, in the registry **and** on its Service.
//
// The Service annotation is the one that lasts: the registry is rebuilt from it at every adopt, so a flag
// kept only here would be forgotten by the next restart - and never seen by another router. Written the
// way the room's other marks are, which does not create a revision (see `Annotate`).
void NRoomRouter::SetAutoUpdate(const std::string & name, bool follow)
{
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(name);
    if (it != fRooms.end()) it->second.autoUpdate = follow;
  }
  std::string error;
  if (!Annotate(name, kAutoUpdateAnnotation, follow ? "on" : "off", error)) {
    NLogWarning("[room] cannot store whether %s follows the deployment's image: %s", name.c_str(), error.c_str());
  }
}

// The image a room is pinned to, read under the registry lock.
std::string NRoomRouter::RoomImage(const std::string & name) const
{
  std::lock_guard<std::mutex> lock(fMutex);
  const auto                  it = fRooms.find(name);
  return it == fRooms.end() ? std::string() : it->second.image;
}

// Records the image a room is rolled onto, under the registry lock.
void NRoomRouter::SetImage(const std::string & name, const std::string & image)
{
  std::lock_guard<std::mutex> lock(fMutex);
  const auto                  it = fRooms.find(name);
  if (it != fRooms.end()) it->second.image = image;
}

// A room's tokens, read under the registry lock.
json NRoomRouter::RoomAccess(const std::string & name) const
{
  std::lock_guard<std::mutex> lock(fMutex);
  const auto                  it = fRooms.find(name);
  if (it == fRooms.end()) return json::object();
  return NRoomRouter::AccessJson(it->second.tokenRw, it->second.tokenRo);
}

// A room's owner, read under the registry lock.
std::string NRoomRouter::RoomOwner(const std::string & name) const
{
  std::lock_guard<std::mutex> lock(fMutex);
  const auto                  it = fRooms.find(name);
  return it == fRooms.end() ? std::string() : it->second.owner;
}

// Whether a caller is one of the configured admins. The list may hold emails or user names, and a
// caller is matched on every identifier they are known by, so a token whose user name differs from
// its email still matches an entry naming either.
bool NRoomRouter::IsAdmin(const NRequestIdentity & identity) const
{
  if (identity.Empty()) return false;
  for (const auto & admin : fConfig.admins) {
    if (identity.Matches(admin)) return true;
  }
  return false;
}

// Records that a caller used the router (throttled inside NRoomStats): this is how a UI user who
// only browses the room list - without entering a room - still appears in the usage statistics.
void NRoomRouter::NoteUi(json & in)
{
  if (!in.is_object() || !fStats.Enabled()) return;
  const NRequestIdentity identity = RequestIdentity(in);
  if (identity.Empty()) return;
  const std::string role =
      IsAdmin(identity) ? "admin" : (GuestCaller(identity) ? "guest" : "owner");
  fStats.SeenUi(identity.Owner(), role, in.value("client", std::string()),
                in.value("client_version", std::string()));
}

// Whether a caller is a guest of the deployment: authenticated, but not on the allowed-user list. The
// router reads the policy itself from the environment rather than reaching for gNHttpServer: the server
// pointer is not guaranteed to be live here (the tests move it around), and the setting - which the
// server also reads - is fixed for the life of the process either way. An empty list makes everyone an
// owner, so this is false for every caller then.
bool NRoomRouter::GuestCaller(const NRequestIdentity & identity) const
{
  static const NAccessPolicy policy = NAccessPolicy::FromEnvironment();
  return policy.IsGuest(identity);
}

bool NRoomRouter::RefuseGuest(const NRequestIdentity & identity, json & out) const
{
  if (!GuestCaller(identity)) return false;
  out["result"] = "failure";
  out["code"]   = "read_only";
  out["error"]  = "A guest may look at the rooms, not change them.";
  return true;
}

// Whether a caller may see and act on a room: see "Ownership and visibility" in the class note.
bool NRoomRouter::MaySee(const NRoomState & room, const NRequestIdentity & identity) const
{
  // A request that says nothing about its caller is an operator's script or the room TUI, which the
  // router has always answered with every room.
  if (identity.Empty()) return true;
  if (IsAdmin(identity)) return true;
  // A room with no owner belongs to nobody, and Matches("") is false for everyone, so nobody but an
  // admin or an anonymous caller is shown it.
  return identity.Matches(room.owner);
}

// The owner a client asserts, used only when nothing verified the request (see RequestIdentity).
std::string NRoomRouter::RequestOwner(json & in)
{
  const json owner = NdmspcRoomMember(in, "owner");
  if (owner.is_string() && !owner.get<std::string>().empty()) return owner.get<std::string>();
  const json query = NdmspcRoomMember(in, "_query");
  if (query.is_string()) {
    const auto params = NRoomRouter::ParseQuery(query.get<std::string>());
    const auto it     = params.find("owner");
    if (it != params.end() && !it->second.empty()) return it->second;
  }
  return {};
}

// The email a client asserts alongside its owner, when it sent one.
std::string NRoomRouter::RequestOwnerEmail(json & in)
{
  const json email = NdmspcRoomMember(in, "owner_email");
  if (email.is_string() && !email.get<std::string>().empty()) return email.get<std::string>();
  const json query = NdmspcRoomMember(in, "_query");
  if (query.is_string()) {
    const auto params = NRoomRouter::ParseQuery(query.get<std::string>());
    const auto it     = params.find("owner_email");
    if (it != params.end() && !it->second.empty()) return it->second;
  }
  return {};
}

// The profile a room/open asks for, when it names one.
//
// Read the way the owner is: the body first, then the query, so a link can carry the size a room is
// wanted at (`?profile=large`) as well as a script that posts it.
std::string NRoomRouter::RequestProfile(json & in)
{
  const json profile = NdmspcRoomMember(in, "profile");
  if (profile.is_string() && !profile.get<std::string>().empty()) return profile.get<std::string>();
  const json query = NdmspcRoomMember(in, "_query");
  if (query.is_string()) {
    const auto params = NRoomRouter::ParseQuery(query.get<std::string>());
    const auto it     = params.find("profile");
    if (it != params.end() && !it->second.empty()) return it->second;
  }
  return {};
}

// The image tag a room/upgrade asks for, when it names one. Read like the profile: body first, then
// the query, so a script can post `{"room":"x","tag":"v1.4.0"}` as well as a link carry `?tag=`.
std::string NRoomRouter::RequestImageTag(json & in)
{
  const json tag = NdmspcRoomMember(in, "tag");
  if (tag.is_string() && !tag.get<std::string>().empty()) return tag.get<std::string>();
  const json query = NdmspcRoomMember(in, "_query");
  if (query.is_string()) {
    const auto params = NRoomRouter::ParseQuery(query.get<std::string>());
    const auto it     = params.find("tag");
    if (it != params.end() && !it->second.empty()) return it->second;
  }
  return {};
}

// The full image a room/upgrade asks for, when it names one (body "image", or "?image=").
std::string NRoomRouter::RequestImage(json & in)
{
  const json image = NdmspcRoomMember(in, "image");
  if (image.is_string() && !image.get<std::string>().empty()) return image.get<std::string>();
  const json query = NdmspcRoomMember(in, "_query");
  if (query.is_string()) {
    const auto params = NRoomRouter::ParseQuery(query.get<std::string>());
    const auto it     = params.find("image");
    if (it != params.end() && !it->second.empty()) return it->second;
  }
  return {};
}

// The caller of a request: what the server verified wins, and the client's own word is the fallback.
NRequestIdentity NRoomRouter::RequestIdentity(json & in)
{
  const NRequestIdentity identity = NRequestIdentity::FromJson(NdmspcRoomMember(in, "_identity"));
  if (identity.verified) return identity;
  // A client may say more than one thing about itself: a user name names what it creates, and the
  // email it adds lets an admin list written in emails recognise it.
  return NRequestIdentity::FromAssertion(NRoomRouter::RequestOwner(in), NRoomRouter::RequestOwnerEmail(in));
}

// The id a room gets when its creator is known: their name in front of it, so that two people can
// both have a room called "mine" without one of them taking the other's. The name is the owner's
// (their user name, as NRequestIdentity::Owner documents it), which keeps the id - a URL, a label
// and a resource name at once - short and free of an '@'.
std::string NRoomRouter::Qualify(const NRequestIdentity & identity, const std::string & id)
{
  const std::string owner = identity.Owner();
  if (owner.empty()) return id;
  return owner + "-" + id;
}

// The room a request names: an id that already names one is that room, and a new id is the caller's.
NRoomRouter::NRoomRef NRoomRouter::Resolve(const std::string & id, const NRequestIdentity & identity) const
{
  const std::string plain = NRoomRouter::RoomName(fConfig, id);
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(plain);
    if (it != fRooms.end()) return {plain, it->second.value.empty() ? id : it->second.value};
  }
  const std::string qualified = NRoomRouter::Qualify(identity, id);
  return {NRoomRouter::RoomName(fConfig, qualified), qualified};
}

// What to tell a caller who asked for a room that is not theirs to use.
std::string NRoomRouter::NotOwnerMessage(const std::string & id, const std::string & owner)
{
  if (owner.empty()) return "Room '" + id + "' has no owner, so it is not yours to use";
  return "Room '" + id + "' belongs to " + owner;
}


std::string NRoomRouter::SvcCollection() const
{
  return "/apis/serving.knative.dev/v1/namespaces/" + fConfig.ns + "/services";
}

std::string NRoomRouter::SvcPath(const std::string & name) const
{
  return SvcCollection() + "/" + name;
}

std::string NRoomRouter::RouteCollection() const
{
  return "/apis/gateway.networking.k8s.io/v1/namespaces/" + fConfig.ns + "/httproutes";
}

std::string NRoomRouter::RoutePath(const std::string & name) const
{
  return RouteCollection() + "/" + name;
}

std::string NRoomRouter::RevisionPath(const std::string & name) const
{
  return "/apis/serving.knative.dev/v1/namespaces/" + fConfig.ns + "/revisions/" + name;
}

// The Revisions of one room's Service (Knative labels each Revision with its Service).
std::string NRoomRouter::RevisionsPath(const std::string & name) const
{
  return "/apis/serving.knative.dev/v1/namespaces/" + fConfig.ns + "/revisions?labelSelector=serving.knative.dev%2Fservice%3D" +
         name;
}

// The images a room has actually run: its Knative revisions, newest first (see the header note).
//
// A Revision stores the image it ran (the pod spec it carries), so this is the room's own version
// history - and the one rollback source that is always valid, since it names images the room has run.
// Reading it needs list access to revisions; when the cluster refuses, this is empty and every caller
// keeps working (a version list is a convenience, never a reason to fail a room).
json NRoomRouter::RoomVersions(const std::string & name, const std::string & currentRevision)
{
  json versions = json::array();
  const auto response = Request("GET", RevisionsPath(name));
  if (response.status != 200) return versions;

  try {
    json items = json::parse(response.body).value("items", json::array());
    if (!items.is_array()) return versions;

    // Newest first. The creation timestamps are RFC 3339, so a string comparison orders them.
    std::sort(items.begin(), items.end(), [](const json & a, const json & b) {
      return a.value("metadata", json::object()).value("creationTimestamp", std::string()) >
             b.value("metadata", json::object()).value("creationTimestamp", std::string());
    });

    for (const auto & item : items) {
      if (!item.is_object()) continue;
      const json        metadata = item.value("metadata", json::object());
      const std::string revision = metadata.value("name", "");
      if (revision.empty()) continue;

      bool active = false;
      for (const auto & condition : item.value("status", json::object()).value("conditions", json::array())) {
        if (condition.value("type", "") == "Active") active = (condition.value("status", "") == "True");
      }

      json entry;
      entry["revision"] = revision;
      entry["created"]  = NRoomRouter::Rfc3339(metadata.value("creationTimestamp", ""));
      entry["active"]   = active;
      entry["current"]  = (!currentRevision.empty() && revision == currentRevision);
      // A Revision carries the pod spec directly (`spec.containers`), not nested like a Service; accept
      // the nested shape too, so either spelling of a revision reads.
      json containers = item.value("spec", json::object()).value("containers", json::array());
      if (!containers.is_array() || containers.empty()) {
        containers = item.value("spec", json::object())
                         .value("template", json::object())
                         .value("spec", json::object())
                         .value("containers", json::array());
      }
      const std::string image = (containers.is_array() && !containers.empty())
                                    ? containers[0].value("image", std::string())
                                    : std::string();
      if (!image.empty()) {
        entry["image"]    = image;
        entry["imageTag"] = NdmspcImageTag(image);
      }
      versions.push_back(std::move(entry));
    }
  }
  catch (const std::exception &) {
    // A response that cannot be read is one this router does not have: an empty history, not a failure.
  }
  return versions;
}

std::string NRoomRouter::SkeletonPath() const
{
  return "/api/v1/namespaces/" + fConfig.ns + "/configmaps/" + fConfig.skeleton;
}

/**
 * @brief The Service annotation holding a room's last session.
 *
 * This is what lets an idle (scaled to zero) room be brought back with the file, navigator and
 * drill-down it had. It is kept on the room's own Knative Service: annotating a Service does not
 * create a revision, so this cannot disturb a running room, and the snapshot survives a router
 * restart because Adopt reads it back.
 */
static const char kNRoomStateAnnotation[] = "ndmspc.io/room-state";

// When a room was last wanted, as a room's own Service remembers it.
//
// The idle clock a room expires by lives in this process, and a restart would otherwise hand every
// room a full idle TTL: a room that had been idle for a day would read as just used, and nothing
// would ever expire. It is stored here (an annotation on the Service, which does not create a
// revision) and read back by Adopt, so a router that comes back knows how long each room had left.
//
// Written rarely - see SeenStoreSeconds - because it is written from the read path.
static const char kNRoomSeenAnnotation[] = "ndmspc.io/room-seen";

/**
 * How often a room's stored idle clock follows the clock in memory, in seconds.
 *
 * A fraction of the TTL, so a short one (a test deployment) stays usable, and never more often than
 * once a minute: the write is an API call on the room's Service, and every read of a room in use
 * moves the clock. With a day-long TTL, that is one call a minute per room at most.
 */
long SeenStoreSeconds(long idleTtlSec)
{
  if (idleTtlSec <= 0) return 0; // no sweep: there is no clock worth preserving
  return std::max<long>(1, std::min<long>(60, idleTtlSec / 10));
}

// The address that serves a room directly, in-cluster. Knative creates one Service per
// revision, named after it - which is exactly what the room's HTTPRoute targets - so this
// reaches the room without going through the gateway (and scales it up on the way).
std::string NRoomRouter::RoomBaseUrl(const std::string & revision) const
{
  if (revision.empty()) return {};
  return "http://" + revision + "." + fConfig.ns + ".svc.cluster.local:80";
}

// The router's own address as seen from a room, which a room uses to report its session and
// to fetch it back when it wakes. Knative exports the Service name as K_SERVICE, so the
// router does not need to be told its own name.
std::string NRoomRouter::RouterBaseUrl() const
{
  const std::string service = NRoomEnv("K_SERVICE", "");
  if (service.empty()) return {};
  return "http://" + service + "." + fConfig.ns + ".svc.cluster.local:80";
}

// Reads and parses the skeleton ConfigMap ("room-skeleton.json" key).
bool NRoomRouter::Skeleton(json & out, std::string & error)
{
  const auto response = Request("GET", SkeletonPath());
  if (response.status != 200) {
    error = "cannot read skeleton ConfigMap '" + fConfig.skeleton + "' (HTTP " +
            std::to_string(response.status) + ")";
    if (response.status <= 0 && !response.body.empty()) error += ": " + response.body;
    return false;
  }
  try {
    const json        configMap = json::parse(response.body);
    const std::string raw       = configMap["data"].value("room-skeleton.json", "");
    if (raw.empty()) {
      error = "skeleton ConfigMap has no 'room-skeleton.json' key";
      return false;
    }
    out = json::parse(raw);
  }
  catch (const std::exception & e) {
    error = std::string("cannot parse skeleton JSON: ") + e.what();
    return false;
  }
  return true;
}

// Creates the object, or merge-patches its spec and annotations when it already exists.
// An object that already holds the name but is not one of ours is never touched: the room fails
// with name_conflict instead, so a name that happens to be taken (the router's own Service above
// all) cannot be overwritten.
bool NRoomRouter::Apply(const std::string & collection, const std::string & item, const json & object,
                        std::string & error, std::string & code)
{
  code.clear();
  const auto current = Request("GET", item);
  if (current.status == 200) {
    json existing;
    try {
      existing = json::parse(current.body);
    }
    catch (const std::exception &) {
      error = "GET " + item + " returned a body that is not JSON";
      return false;
    }
    if (!NRoomRouter::HasRoomLabel(existing)) {
      error = "refusing to modify " + item + ": it is not a room (no " + std::string(kNRoomLabel) +
              " label). Pick another room id, or remove whatever owns that name";
      code  = kNameConflict;
      return false;
    }
    json patch;
    patch["spec"] = object.value("spec", json::object());
    // The annotations travel with the spec, because they are part of what a room is: its size (see
    // kProfileAnnotation) has to survive a resize, so the next open - or a router that restarts -
    // still knows which profile the room was last asked for. Only the keys this object carries are
    // touched, so the session snapshot stored beside them is left alone.
    const json annotations = object.value("metadata", json::object()).value("annotations", json::object());
    if (annotations.is_object() && !annotations.empty()) {
      patch["metadata"]["annotations"] = annotations;
    }
    const auto response = Request("PATCH", item, patch.dump(), "application/merge-patch+json");
    if (response.status < 200 || response.status >= 300) {
      error = "PATCH " + item + " failed (HTTP " + std::to_string(response.status) + "): " + response.body;
      return false;
    }
    return true;
  }
  if (current.status != 404) {
    error = "GET " + item + " failed (HTTP " + std::to_string(current.status) + "): " + current.body;
    return false;
  }
  const auto response = Request("POST", collection, object.dump());
  if (response.status < 200 || response.status >= 300) {
    error = "POST " + collection + " failed (HTTP " + std::to_string(response.status) + "): " + response.body;
    return false;
  }
  return true;
}

// Stores something a room has to keep on its own Knative Service: its session snapshot, and why its
// container last died. An annotation is the place for state that has to outlive this process but
// belongs to the room rather than to the router.
bool NRoomRouter::Annotate(const std::string & name, const std::string & key, const std::string & value,
                           std::string & error)
{
  json patch;
  patch["metadata"]["annotations"][key] = value;

  const auto response =
      Request("PATCH", SvcPath(name), patch.dump(), "application/merge-patch+json");
  if (response.status < 200 || response.status >= 300) {
    error = "PATCH " + SvcPath(name) + " failed (HTTP " + std::to_string(response.status) +
            "): " + response.body;
    return false;
  }
  return true;
}

// Drops something a room keeps on its own Knative Service (see Annotate). A merge patch that sets an
// annotation to JSON null removes the key, which is how a cleared session stops being replayed.
bool NRoomRouter::ClearAnnotation(const std::string & name, const std::string & key, std::string & error)
{
  json patch;
  patch["metadata"]["annotations"][key] = nullptr;

  const auto response =
      Request("PATCH", SvcPath(name), patch.dump(), "application/merge-patch+json");
  if (response.status < 200 || response.status >= 300) {
    error = "PATCH " + SvcPath(name) + " failed (HTTP " + std::to_string(response.status) +
            "): " + response.body;
    return false;
  }
  return true;
}

// Returns a room's stored session snapshot.
//
// The registry is process-local, so a router restart (or a scale-from-zero) loses it while the
// snapshot itself survives on the room's own Service - read it back from there rather than
// telling a room that has one that it has none.
std::string NRoomRouter::Snapshot(const std::string & name, const std::string & id)
{
  std::string text;
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(name);
    if (it != fRooms.end()) text = it->second.snapshot;
  }
  if (!text.empty()) return text;

  const auto response = Request("GET", SvcPath(name));
  if (response.status == 200) {
    try {
      const json svc         = json::parse(response.body);
      const json annotations = svc.value("metadata", json::object()).value("annotations", json::object());
      text                   = annotations.value(kNRoomStateAnnotation, std::string());
    }
    catch (const std::exception &) {
    }
  }
  if (text.empty()) return text;

  {
    std::lock_guard<std::mutex> lock(fMutex);
    NRoomState &           state = fRooms[name];
    state.name                        = name;
    state.value                       = id;
    state.snapshot                    = text;
    if (state.lastSeen == 0) state.lastSeen = NdmspcRoomNow();
  }
  NLogInfo("[room] %s: read its stored session back from the Service", name.c_str());
  return text;
}

// Remembers a room's session: in the registry, and on the room's Service so it outlives this
// process. Annotating cannot disturb the room (it does not change the spec, so no new revision).
void NRoomRouter::StoreSnapshot(const std::string & name, const std::string & id, const std::string & text)
{
  {
    std::lock_guard<std::mutex> lock(fMutex);
    NRoomState &           state = fRooms[name];
    state.name                        = name;
    state.value                       = id;
    state.snapshot                    = text;
    if (state.lastSeen == 0) state.lastSeen = NdmspcRoomNow();
  }

  std::string error;
  if (!Annotate(name, kNRoomStateAnnotation, text, error)) {
    NLogWarning("[room] cannot store the session of %s: %s", name.c_str(), error.c_str());
  }

  // A view watching this room's session (topic `room/<id>`) sees it change now rather than at the next
  // tick: this is the one place a session is stored, so every path that changes one comes through here.
  PublishNow();
}

json NRoomRouter::ServiceObject(const NRoomConfig & cfg, const std::string & name, const std::string & value,
                                const std::string & stateUrl, const json & access, const std::string & owner,
                                const json & skeleton, const std::string & profile, const json & resources,
                                const std::string & image)
{
  json service;
  service["apiVersion"]                      = "serving.knative.dev/v1";
  service["kind"]                            = "Service";
  service["metadata"]["name"]                = name;
  service["metadata"]["namespace"]           = cfg.ns;
  service["metadata"]["labels"][kNRoomLabel] = NRoomRouter::Slug(value, 63);
  service["spec"]                            = skeleton.value("serviceSpec", json::object());

  // The label marks the object as a room and can hold only a slug of the id; the id itself - which
  // an email address qualifies, and a label value may not contain - travels in an annotation, so the
  // router can read the room back after a restart knowing exactly which id it was.
  service["metadata"]["annotations"][kRoomIdAnnotation] = value;

  // Keep the room's access tokens on the Service itself: a room scales to zero and the router can
  // restart, and both have to come back knowing which links still open this room. Annotating the
  // metadata does not create a revision, so a running room is not disturbed.
  if (!access.is_null() && !access.empty()) {
    service["metadata"]["annotations"][kAccessAnnotation] = access.dump();
  }

  // Its owner is kept there for the same reason: whoever created the room stays its owner across a
  // restart, an idle room waking up, and a restore.
  if (!owner.empty()) {
    service["metadata"]["annotations"][kOwnerAnnotation] = owner;
  }

  // And its profile, for the same reason: the size a room was asked for is part of what it is, so a
  // restart (and every payload) still knows it without the caller repeating the choice.
  if (!profile.empty()) {
    service["metadata"]["annotations"][kProfileAnnotation] = profile;
  }

  // And the image it runs, for the same reason: the tag a room is on is part of what it is, so a new
  // release does not move it and a restart still knows what it was pinned to (see "Room image").
  if (!image.empty()) {
    service["metadata"]["annotations"][kImageAnnotation] = image;
  }

  // Tag the server with the room id so a room can tell which room it is, tell it where to report
  // its session, and hand it the tokens its own traffic has to carry. A value the skeleton
  // already sets wins.
  json & containers = service["spec"]["template"]["spec"]["containers"];
  if (!containers.is_array() || containers.empty()) containers = json::array({json::object()});
  // The image the room is pinned to wins over the skeleton's own (which is why a room keeps the tag
  // it was created on); an empty one leaves the skeleton's image in place.
  if (!image.empty()) containers[0]["image"] = image;
  json & env = containers[0]["env"];
  if (!env.is_array()) env = json::array();

  auto ensureEnv = [&env](const std::string & key, const std::string & value) {
    if (value.empty()) return;
    for (const auto & item : env) {
      if (item.value("name", "") == key) return;
    }
    json entry;
    entry["name"]  = key;
    entry["value"] = value;
    env.push_back(entry);
  };
  ensureEnv("NDMSPC_ROOM", value);
  ensureEnv("NDMSPC_ROOM_STATE_URL", stateUrl);
  // Where this room is reached from a client, so a macro it writes can name a stored file by URL
  // (see NHttpServer::FileUrl). The router is the half that knows the deployment's public base.
  ensureEnv("NDMSPC_ROOM_URL_BASE", cfg.urlBase);
  ensureEnv("NDMSPC_ROOM_PARAM", cfg.param);
  if (!access.is_null() && !access.empty()) ensureEnv(kAccessEnv, access.dump());

  // What the room's profile allows it to use. The skeleton carries no resources of its own, so this
  // is where a room's size is decided - and re-deciding it (another profile on a later open) is what
  // resizes a room.
  if (resources.is_object() && !resources.empty()) {
    containers[0]["resources"] = resources;
  }

  return service;
}

json NRoomRouter::RouteObject(const NRoomConfig & cfg, const std::string & name, const std::string & value,
                              const std::string & revision, const json & skeleton)
{
  json route;
  route["apiVersion"]                      = "gateway.networking.k8s.io/v1";
  route["kind"]                            = "HTTPRoute";
  route["metadata"]["name"]                = name;
  route["metadata"]["namespace"]           = cfg.ns;
  route["metadata"]["labels"][kNRoomLabel] = NRoomRouter::Slug(value, 63);

  route["spec"]["parentRefs"] = json::array({skeleton.value("routeParentRef", json::object())});
  if (skeleton.contains("routeHostname") && skeleton["routeHostname"].is_string()) {
    route["spec"]["hostnames"] = json::array({skeleton["routeHostname"].get<std::string>()});
  }

  json param;
  param["name"]  = cfg.param;
  param["type"]  = "Exact";
  param["value"] = value;
  json match;
  match["queryParams"] = json::array({param});

  // The activator needs these to route and scale the pinned revision.
  json headerNamespace;
  headerNamespace["name"]  = "Knative-Serving-Namespace";
  headerNamespace["value"] = cfg.ns;
  json headerRevision;
  headerRevision["name"]  = "Knative-Serving-Revision";
  headerRevision["value"] = revision;

  json filter;
  filter["type"]                             = "RequestHeaderModifier";
  filter["requestHeaderModifier"]["set"]     = json::array({headerNamespace, headerRevision});

  json backend;
  backend["name"] = revision;
  backend["port"] = 80;

  json rule;
  rule["matches"]     = json::array({match});
  rule["filters"]     = json::array({filter});
  rule["backendRefs"] = json::array({backend});
  route["spec"]["rules"] = json::array({rule});
  return route;
}

// A room's pods, as the cluster answered them ({} when it did not).
json NRoomRouter::RoomPods(const std::string & name, const std::string & revision)
{
  // Knative labels each pod with its revision; before one exists, fall back to the room's service.
  const std::string selector = revision.empty() ? ("serving.knative.dev%2Fservice%3D" + name)
                                                : ("serving.knative.dev%2Frevision%3D" + revision);

  const auto response = Request("GET", PodsPath(selector));
  if (response.status != 200) return json::object();

  try {
    return json::parse(response.body);
  }
  catch (const std::exception &) {
    return json::object();
  }
}

// The scheduler's own words for a pod it cannot place.
//
// A Knative Service only ever reports "waiting for a Revision to become ready"; the reason lives on
// the pod ("0/1 nodes are available: 1 Insufficient cpu"), so that is where this looks. Returns
// kTRUE when a pod of that revision is reported unschedulable, with the message in reason.
bool NRoomRouter::PodUnschedulable(const json & pods, std::string & reason)
{
  // Bound to a name, like every list this file walks: `value()` returns a temporary, and a range-for
  // over one iterates memory that is already gone (it survives by luck, or segfaults).
  const json items = pods.value("items", json::array());
  for (const auto & pod : items) {
    const json conditions = pod.value("status", json::object()).value("conditions", json::array());
    for (const auto & condition : conditions) {
      if (condition.value("type", "") != "PodScheduled" || condition.value("status", "") != "False") continue;
      if (condition.value("reason", "") != "Unschedulable") continue;
      reason = condition.value("message", "the cluster cannot place the room's pod");
      return true;
    }
  }
  return false;
}

NRoomRouter::Wait NRoomRouter::WaitReady(const std::string & name, std::string & revision, std::string & error,
                                         std::string & code)
{
  // The deadline is measured in milliseconds rather than with NdmspcRoomNow(), which truncates to
  // whole seconds: `now + readyTimeoutSec` then left a window of anywhere between 1ms and 1000ms for
  // a 1s timeout, while the poll below sleeps a full second between rounds. The second poll that a
  // repeated scheduler verdict needs then often never ran, and the room reported a bare "timed out"
  // (a failure) instead of "pending" with the cluster's own reason. Which verdict a room gets must
  // not depend on where in the second its creation happened to start.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(fConfig.readyTimeoutSec);
  std::string lastMessage;
  std::string lastUnschedulable; // the last verdict the scheduler gave, kept even when it stops repeating
  long        lastUnschedulableAt = 0; // when it gave it
  std::string currentVerdict;    // this poll's verdict, which is what the repeat count is about
  int         unschedulableSeen = 0;
  std::string lastFailure;       // why its container keeps dying, and how often in a row
  int         failureSeen = 0;

  while (std::chrono::steady_clock::now() < deadline) {
    // A room closed while this wait runs must stop at once. The poll below talks to the cluster every
    // second, and a close cancels the room rather than the wait (see CloseRoom), so without this the
    // worker would keep polling for a room nobody wants until the readiness timeout expires.
    {
      std::lock_guard<std::mutex> lock(fMutex);
      const auto                  it = fRooms.find(name);
      if (it == fRooms.end() || it->second.cancel) {
        error = "room " + name + " was closed while it was becoming ready";
        return Wait::Aborted;
      }
    }

    const auto response = Request("GET", SvcPath(name));
    if (response.status == 200) {
      try {
        const json        svc        = json::parse(response.body);
        const json        status     = svc.value("status", json::object());
        const json        metadata   = svc.value("metadata", json::object());
        const std::string created    = status.value("latestCreatedRevisionName", "");
        const std::string ready      = status.value("latestReadyRevisionName", "");
        const int         generation = NdmspcRoomInt(metadata, "generation");
        const int         observed   = NdmspcRoomInt(status, "observedGeneration");

        // The room serves the spec just applied only once the controller has observed that
        // generation and the newest revision is the ready one. Waiting merely for "some ready
        // revision" would pin this room's HTTPRoute - and the ?room= traffic with it - to the
        // previous revision after any spec change (a new image, a new env var), silently
        // leaving the room on the old code. Comparing created with ready is not enough on its
        // own: both still describe the previous spec until the status catches up.
        if (generation > 0 && observed >= generation && !created.empty() && created == ready) {
          revision = ready;
          return Wait::Ready;
        }

        // A pod that is not becoming ready says why in its own two ways, and both are worth more than
        // the Service's silence: the scheduler refusing to place it, and a container that keeps
        // dying. Either verdict has to repeat, so a race while another room scales up, or a container
        // that is merely restarting, cannot fail a room.
        const json  pods = RoomPods(name, created);
        std::string unschedulable;
        if (PodUnschedulable(pods, unschedulable)) {
          if (unschedulable == currentVerdict) {
            ++unschedulableSeen;
          }
          else {
            currentVerdict    = unschedulable;
            unschedulableSeen = 1;
          }
          // Kept whatever happens next: a verdict that a later poll did not repeat is still the reason
          // the room did not come up, and the timeout below reports it instead of a bare "timed out".
          lastUnschedulable   = unschedulable;
          lastUnschedulableAt = NdmspcRoomNow();
          if (unschedulableSeen >= 2) {
            // Waiting for resources, not a failure: the room is left as the scheduler left it, and
            // comes up by itself once the cluster has room for its pod (see ConvergePending).
            error = NRoomRouter::UnschedulableError(unschedulable);
            code  = NRoomRouter::kNoCapacity;
            return Wait::Pending;
          }
        }
        else {
          currentVerdict    = std::string();
          unschedulableSeen = 0;
        }

        // A container the kernel killed - the room outgrew its profile - leaves nothing but this.
        const json roomPods = pods.value("items", json::array());
        json       failure;
        json       failurePod;
        for (const auto & pod : roomPods) {
          const json found = NRoomRouter::PodFailure(pod);
          if (found.empty()) continue;
          failure    = found;
          failurePod = pod;
          break;
        }
        if (!failure.empty()) {
          // Remember it whether or not the creation fails: a client that is not waiting for this
          // room still deserves to see why it cannot come up.
          NoteTermination(name, NRoomRouter::PodTermination(failurePod));
          const std::string reason = failure.value("reason", std::string());
          if (reason == lastFailure) {
            ++failureSeen;
          }
          else {
            lastFailure = reason;
            failureSeen = 1;
          }
          if (failureSeen >= 2) {
            error = NRoomRouter::TerminationMessage(reason, failure.value("exitCode", 0));
            code  = NRoomRouter::kContainerError;
            return Wait::Failed;
          }
        }
        else {
          lastFailure.clear();
          failureSeen = 0;
        }

        const json conditions = status.value("conditions", json::array());
        for (const auto & condition : conditions) {
          if (condition.value("type", "") == "Ready") lastMessage = condition.value("message", "");
        }
      }
      catch (const std::exception &) {
      }
    }
    // Poll again after a second, but never past the deadline: sleeping the whole second when only
    // part of it is left would drop the last poll, and with it the repeat a scheduler verdict needs.
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) break;
    std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(std::chrono::seconds(1), deadline - now));
  }
  error = "timed out waiting for room " + name + " to become ready";
  // A verdict from the last few seconds is the cluster still refusing to place the pod; an older one
  // describes a pod that has since been scheduled (and failed for some other reason, e.g. an image it
  // cannot pull), which must not be reported as "waiting for resources".
  constexpr long kFreshVerdictSec = 5;
  if (!lastUnschedulable.empty() && lastUnschedulableAt >= NdmspcRoomNow() - kFreshVerdictSec) {
    // The cluster has no room for the pod, even though the verdict did not repeat inside the window.
    // That is still a room waiting for resources, not a failure: deleting its Service here would throw
    // away the only object that can still come up when capacity frees (see EnsurePending).
    error += " (its pod is still unschedulable: " + lastUnschedulable + ")";
    code = NRoomRouter::kNoCapacity;
    return Wait::Pending;
  }
  if (!lastMessage.empty()) {
    error += ": " + lastMessage;
  }
  return Wait::Failed;
}

// Deletes a room's Service and HTTPRoute - but only objects that are actually rooms. The router
// must never take out anything it did not create, so whatever holds the name is read back first and
// left alone when it carries no room label.
void NRoomRouter::Delete(const std::string & name)
{
  const auto service = Request("GET", SvcPath(name));
  if (service.status == 200) {
    try {
      if (!NRoomRouter::HasRoomLabel(json::parse(service.body))) {
        NLogWarning("[room] not deleting %s: it is not a room (no %s label)", name.c_str(), kNRoomLabel);
      }
      else {
        Request("DELETE", SvcPath(name));
      }
    }
    catch (const std::exception & e) {
      NLogWarning("[room] not deleting %s: cannot read it back (%s)", name.c_str(), e.what());
    }
  }

  const auto route = Request("GET", RoutePath(name));
  if (route.status == 200) {
    try {
      if (NRoomRouter::HasRoomLabel(json::parse(route.body))) {
        Request("DELETE", RoutePath(name));
      }
    }
    catch (const std::exception & e) {
      NLogWarning("[room] not deleting the route of %s: cannot read it back (%s)", name.c_str(), e.what());
    }
  }
}

// Adopts rooms that already exist in the cluster into the in-memory registry.
// The registry is process-local, so a router restart (image rollout, new
// revision) would otherwise lose every room it had created and never expire
// them. Rooms carry the ndmspc.io/room label, so they can be listed back; the
// unknown "last seen" is taken as now, giving each adopted room a full TTL from
// this point. Runs once per process.
//
// Every action that reads the registry adopts first (list, status, close,
// backup, restore, open): the registry is a cache of the cluster, and an action
// answering from a cache that has not been filled reports the rooms that exist
// as if they did not - an empty list, an untracked room, an empty backup.
//
// Note: keep this plain (no std::call_once/once_flag) - the ROOT interpreter
// compiles this macro at load time and failed to materialize the JIT symbols
// with those constructs in place.

void NRoomRouter::Adopt()
{
  {
    std::lock_guard<std::mutex> lock(fAdoptMutex);
    if (fAdopted) return;
    fAdopted = true;
  }

  const NRoomConfig & cfg = fConfig;
  if (cfg.apiServer.empty()) return;

  const auto response =
      Request("GET", SvcCollection() + "?labelSelector=ndmspc.io%2Froom");
  if (response.status != 200) {
    NLogWarning("[room] cannot adopt existing rooms (HTTP %d)", response.status);
    return;
  }
  try {
    const json items   = json::parse(response.body).value("items", json::array());
    size_t     adopted = 0;
    // Rooms whose clock was never written down: written after the lock, off this request's path.
    std::vector<std::pair<std::string, long>> toStore;
    // What the current skeleton says a room runs, and the rooms the cluster holds that no longer
    // match it - rolled back into shape below, off the request path. A skeleton that names no image
    // leaves desiredImage empty and every room on the image it already has.
    json        skeleton;
    std::string desiredImage;
    {
      std::string skeletonError;
      if (Skeleton(skeleton, skeletonError)) desiredImage = NdmspcRoomImage(skeleton);
    }
    std::vector<std::pair<std::string, std::string>> stale; // Kubernetes name -> room id
    {
      std::lock_guard<std::mutex> lock(fMutex);
      for (const auto & item : items) {
        const json        metadata = item.value("metadata", json::object());
        const std::string name     = metadata.value("name", "");
        if (name.empty()) continue;
        NRoomState & state = fRooms[name];
        state.name              = name;
        if (state.value.empty()) {
          // The id is in the annotation; the label carries only its slug, because a label value
          // cannot hold the '@' of the email an id may be qualified with. A room created before that
          // annotation existed has the id in the label itself, which is what this falls back to.
          const json annotations = metadata.value("annotations", json::object());
          state.value            = annotations.value(kRoomIdAnnotation, "");
          if (state.value.empty()) {
            state.value = metadata.value("labels", json::object()).value(kNRoomLabel, "");
          }
        }
        if (state.revision.empty()) {
          state.revision = item.value("status", json::object()).value("latestReadyRevisionName", "");
        }
        // How long this room had left, as its own Service remembers it (see kNRoomSeenAnnotation).
        // A room with nothing stored is one this router is seeing for the first time: it is taken as
        // wanted now, which is what a room created before this existed deserves rather than expiring
        // the moment the router comes up.
        long seen = 0;
        try {
          seen = std::stol(metadata.value("annotations", json::object()).value(kNRoomSeenAnnotation, "0"));
        }
        catch (const std::exception &) {
          seen = 0;
        }
        if (state.lastSeen == 0) state.lastSeen = seen > 0 ? seen : NdmspcRoomNow();
        if (seen > 0) {
          state.seenStoredAt = seen;
        }
        else if (metadata.value("labels", json::object()).contains(kNRoomLabel)) {
          // Nothing was stored, so this room has never had its clock written down - and an idle room
          // never would, since only a read of a room in use moves it (see Touch). Writing the clock
          // it is being adopted with is what gives it one to come back to; the next restart reads
          // this instead of handing the room a full TTL again.
          //
          // Only for a Service that carries the room label: that is what says the router wrote it.
          // A name that resolves to something else is not a room to annotate, whatever it holds.
          toStore.emplace_back(name, state.lastSeen);
        }
        if (state.snapshot.empty()) {
          state.snapshot = metadata.value("annotations", json::object()).value(kNRoomStateAnnotation, "");
        }
        if (state.tokenRw.empty() || state.tokenRo.empty()) {
          // Read the tokens back from the room's own Service. A room that predates them has none,
          // and is left that way: minting here would roll a new revision on a running room.
          const std::string text = metadata.value("annotations", json::object()).value(kAccessAnnotation, "");
          if (!text.empty()) {
            try {
              const json access = json::parse(text);
              if (state.tokenRw.empty()) state.tokenRw = access.value("rw", "");
              if (state.tokenRo.empty()) state.tokenRo = access.value("ro", "");
            }
            catch (const std::exception &) {
            }
          }
        }
        if (state.owner.empty()) {
          // Same for the owner: a room created before ownership existed has none, and stays unowned
          // rather than being handed to whoever asks for it next.
          state.owner = metadata.value("annotations", json::object()).value(kOwnerAnnotation, "");
        }
        if (state.profile.empty()) {
          // And its size: a room keeps the profile it was created with, so opening it again does not
          // silently resize it. A room created before profiles existed has none, and takes the
          // skeleton's default the next time it is opened.
          state.profile = metadata.value("annotations", json::object()).value(kProfileAnnotation, "");
          // Whether this room follows the deployment's image (see kAutoUpdateAnnotation); absent, it does
          // not - a room nobody has asked about stays on the revision it runs.
          state.autoUpdate =
              metadata.value("annotations", json::object()).value(kAutoUpdateAnnotation, std::string()) == "on";
        }
        if (state.image.empty()) {
          // The image it is pinned to: the annotation this router wrote when it created or last
          // rolled the room, or - for a room created before image pinning existed - the image its own
          // Service already carries, so the read itself never moves a room onto the skeleton's image.
          state.image = metadata.value("annotations", json::object()).value(kImageAnnotation, "");
          if (state.image.empty()) state.image = NdmspcFirstImage(item.value("spec", json::object()));
        }
        if (state.lastReason.empty()) {
          // And why it died last: the pod that said so is long gone (which is what the annotation is
          // for), and a room that comes back should still be able to tell a client that its
          // predecessor ran out of memory. An annotation that cannot be read is one this router does
          // not have, not a reason to fail the adoption.
          try {
            const json reason = json::parse(
                metadata.value("annotations", json::object()).value(kLastErrorAnnotation, ""));
            state.lastReason   = reason.value("reason", std::string());
            state.lastExit     = reason.value("exitCode", 0);
            state.lastAt       = reason.value("at", 0L);
            state.lastRestarts = reason.value("restarts", 0);
          }
          catch (const std::exception &) {
          }
        }
        if (state.phase.empty()) {
          // A Service that is not serving, and that this process is not creating, is one whose wait
          // for resources outlived the router (or another router's creation in flight). Mark it
          // pending, so room/list and room/status report the wait - and so the next read finishes it
          // once the cluster has placed its pod.
          bool       ready      = false;
          const json conditions = item.value("status", json::object()).value("conditions", json::array());
          for (const auto & condition : conditions) {
            if (condition.value("type", "") == "Ready") ready = (condition.value("status", "") == "True");
          }
          if (!ready) {
            state.phase = "pending";
            // A restart cannot know when this wait began, so its clock starts now. Without it an
            // adopted room would wait for ever, which is exactly what NDMSPC_ROOM_PENDING_TTL exists
            // to bound (the Service carries no record of the wait).
            state.pendingAt = NdmspcRoomNowMs();
          }
        }
        // This room is off the image the skeleton names, and the deployment asks for convergence
        // (NDMSPC_ROOM_AUTO_UPDATE): it is one the router was upgraded past while it was idle, and it
        // is rolled onto the current image below, off the request path. Off by default, so a new
        // release leaves existing rooms exactly where they are (see "Room image").
        if (cfg.autoUpdate && !desiredImage.empty() && state.image != desiredImage) {
          stale.emplace_back(name, state.value);
        }
        ++adopted;
      }
    }
    // Off the request path, like every other write this router makes to a room's Service: the clock
    // each of these rooms was adopted with is what a later restart has to find.
    for (const auto & entry : toStore) {
      const std::string name = entry.first;
      const long        seen = entry.second;
      auto              done = std::make_shared<std::atomic<bool>>(false);
      SpawnWorker(name, std::thread([this, name, seen, done]() {
                    std::string error;
                    if (!Annotate(name, kNRoomSeenAnnotation, std::to_string(seen), error)) {
                      NLogInfo("[room] cannot store when %s was last wanted: %s", name.c_str(), error.c_str());
                    }
                    done->store(true);
                  }),
                  done);
    }
    // Bring the idle rooms the new skeleton no longer matches back into shape: their Service is rolled
    // (a new revision, and no pod - a room runs at zero) and their HTTPRoute repinned to it, so the
    // next time somebody wakes the room they get the image the router was upgraded to. A room in use is
    // left alone (see ReconcileRoom). Off the request path, like the annotation writes above.
    if (!stale.empty()) {
      ReapWorkers();
      auto done = std::make_shared<std::atomic<bool>>(false);
      SpawnWorker(std::string(), std::thread([this, stale, skeleton, desiredImage, done]() {
                    for (const auto & room : stale) {
                      try {
                        ReconcileRoom(room.first, room.second, skeleton, desiredImage, /*force=*/false);
                      }
                      catch (const std::exception & e) {
                        NLogWarning("[room] cannot reconcile %s: %s", room.first.c_str(), e.what());
                      }
                    }
                    done->store(true);
                  }),
                  done);
    }
    if (adopted > 0) NLogInfo("[room] adopted %zu existing room(s)", adopted);
  }
  catch (const std::exception & e) {
    NLogWarning("[room] cannot parse existing rooms: %s", e.what());
  }
}

// Rolls one room onto `image` (see "Room image" in the header note).
//
// Best-effort and never destructive: a step that does not go through leaves the room on the revision
// it is already serving - its route still pins it, so the next wake-up answers exactly as before.
// A room somebody is in is left alone unless `force` is set, since rolling it replaces the revision
// under an open websocket.
void NRoomRouter::ReconcileRoom(const std::string & name, const std::string & value, const json & skeleton,
                                const std::string & image, bool force)
{
  if (image.empty()) return; // nothing to roll onto
  NRoomState room;
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(name);
    // Gone (closed while this ran) or being created right now: not this worker's to touch.
    if (it == fRooms.end() || it->second.preparing) return;
    room = it->second;
  }
  // Somebody is in it: leave it on the image it is serving with, rather than replace its revision
  // under an open websocket - unless the caller asked for the room to be rolled anyway.
  if (!force && RoomInUse(room)) return;

  // The room keeps the size it was created with. A profile the skeleton no longer defines stops the
  // reconcile rather than resizing the room: being brought up to date is not being resized.
  std::string       profileError;
  const std::string profile = NRoomRouter::ProfileName(skeleton, room.profile, profileError);
  if (!profileError.empty()) {
    NLogWarning("[room] not reconciling %s: %s", name.c_str(), profileError.c_str());
    return;
  }
  const json resources = NRoomRouter::ProfileResources(skeleton, profile, profileError);
  if (!profileError.empty()) {
    NLogWarning("[room] not reconciling %s: %s", name.c_str(), profileError.c_str());
    return;
  }

  const json  service = NRoomRouter::ServiceObject(fConfig, name, value, RouterBaseUrl(),
                                                   NRoomRouter::AccessJson(room.tokenRw, room.tokenRo), room.owner,
                                                   skeleton, profile, resources, image);
  std::string error;
  std::string code;
  if (!Apply(SvcCollection(), SvcPath(name), service, error, code)) {
    NLogError("[room] cannot reconcile %s: %s", name.c_str(), error.c_str());
    return;
  }

  // Wait for the new revision to be the ready one: a room runs at zero, so this needs no pod. The
  // room's route still pins the previous revision, which is what keeps it serving if this does not
  // come through.
  std::string revision;
  if (WaitReady(name, revision, error, code) != Wait::Ready) {
    NLogWarning("[room] cannot reconcile %s: %s", name.c_str(), error.c_str());
    return;
  }

  if (!Apply(RouteCollection(), RoutePath(name),
             NRoomRouter::RouteObject(fConfig, name, value, revision, skeleton), error, code)) {
    NLogError("[room] cannot repin the route of %s: %s", name.c_str(), error.c_str());
    return;
  }

  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(name);
    // Deliberately no Touch: being brought up to date is not somebody using the room, and the idle
    // clock it is counting down must not move for it.
    if (it != fRooms.end()) {
      it->second.revision = revision;
      it->second.image    = image;
    }
  }
  NLogInfo("[room] reconciled %s onto %s (%s)", value.c_str(), image.c_str(), revision.c_str());
}

// Whether a room is in use, which the router can only tell from its pod.
//
// Traffic into a room goes gateway -> room and never reaches the router, so a websocket or an API call
// into a room cannot refresh its lastSeen, and the router has no other way to hear about one. What it
// can see is the pod: Knative keeps a room's pod running for as long as anything is using the room
// (an open websocket counts), and scales it to zero about a minute after the last request. So a
// running pod is the witness that somebody is in there - and a room nobody is in, whose pod has gone,
// is what the idle TTL is for.
bool NRoomRouter::RoomInUse(const NRoomState & room)
{
  if (room.revision.empty()) return false;

  const auto response = Request("GET", RevisionPath(room.revision));
  if (response.status != 200) return false;

  try {
    // The same number room/list reports as `replicas`: what the room's latest revision is actually
    // running, not what it would like to run.
    return json::parse(response.body).value("status", json::object()).value("actualReplicas", 0) > 0;
  }
  catch (const std::exception &) {
    // Unreadable is not evidence of use; the room may still be expired.
    return false;
  }
}

// Deletes rooms that have not been touched within NDMSPC_ROOM_IDLE_TTL, and are not in use.
//
// A room is idle when nothing has wanted it for the TTL: nobody asked the router about it, and its pod
// is not running. Asking (room/open, room/status) refreshes it, and so does finding its pod up - so a
// room somebody is working in survives as long as they are in it, and then for the TTL.
//
// Runs on every reading action as well as on room/open, so the TTL is enforced while a view polls
// rather than only when a room is next opened.
void NRoomRouter::Sweep()
{
  const NRoomConfig & cfg = fConfig;
  if (cfg.idleTtlSec <= 0 && cfg.pendingTtlSec <= 0) return;

  const long now = NdmspcRoomNow();

  // A room that has been waiting for cluster resources past NDMSPC_ROOM_PENDING_TTL is no longer
  // "about to come up": it is reported failed, with the wait and the reason. Its Service is kept, so
  // opening the room again retries the same room rather than creating a second one - and the idle TTL
  // below removes it once it has also gone unused.
  //
  // The wait is measured in milliseconds: comparing whole seconds reported a room stamped at x.99 as
  // a full second old when it was read at x+1.01, so a 1s TTL expired it the instant it began to
  // wait - which is a boundary a fast machine never crosses and a loaded one does.
  if (cfg.pendingTtlSec > 0) {
    const long                  nowMs = NdmspcRoomNowMs();
    std::vector<NRoomState>     expired;
    {
      std::lock_guard<std::mutex> lock(fMutex);
      for (const auto & entry : fRooms) {
        if (entry.second.phase == "pending" && entry.second.pendingAt > 0 &&
            nowMs - entry.second.pendingAt >= cfg.pendingTtlSec * 1000) {
          expired.push_back(entry.second);
        }
      }
    }
    for (const auto & room : expired) {
      const std::string message = "the cluster had no room for this room's pod for " +
                                  NdmspcRoomDuration(cfg.pendingTtlSec) +
                                  " - open the room again when capacity frees";
      NLogInfo("[room] %s waited for resources for %lds; reporting it failed (its Service is kept)",
               room.name.c_str(), (nowMs - room.pendingAt) / 1000);
      EnsureFinish(room.name, "", "", message, kNoCapacity);
    }
  }

  if (cfg.idleTtlSec <= 0) return;

  const long              cutoff = now - cfg.idleTtlSec;
  std::vector<NRoomState> candidates;
  {
    std::lock_guard<std::mutex> lock(fMutex);
    for (const auto & entry : fRooms) {
      // A room being created is never expired: it has no session yet, and its creation would be
      // deleted out from under the worker. Neither is a room waiting for resources: it is not idle,
      // it is waiting on the cluster, and expiring it would make it disappear out of a view that is
      // watching it - room/close is how a user takes one back.
      if (entry.second.lastSeen < cutoff && !entry.second.preparing && entry.second.phase != "pending") {
        candidates.push_back(entry.second);
      }
    }
  }

  for (const auto & room : candidates) {
    if (RoomInUse(room)) {
      // Somebody is in it (its pod would have gone by now if not): that is a use, so the clock starts
      // from here - which is also what the room's reported expiry counts down from.
      Touch(room.name);
      continue;
    }

    {
      // Re-checked under the lock: a room opened again while this ran is no longer the door's to close.
      std::lock_guard<std::mutex> lock(fMutex);
      const auto                  it = fRooms.find(room.name);
      if (it == fRooms.end() || it->second.lastSeen >= cutoff || it->second.preparing ||
          it->second.phase == "pending") {
        continue;
      }
      fRooms.erase(it);
      fRoomLive.erase(room.name);
    }
    NLogInfo("[room] expiring idle room %s (idle > %lds)", room.name.c_str(), cfg.idleTtlSec);
    fStats.RoomEvent("expire", room.value, room.owner, room.profile, room.image,
                     room.image.empty() ? "" : NdmspcImageTag(room.image), NdmspcServerVersion(),
                     "idle_s=" + std::to_string(NdmspcRoomNow() - room.lastSeen));
    Delete(room.name);
  }
}

void NRoomRouter::CloseRoom(const std::string & value)
{
  const std::string name = NRoomRouter::RoomName(fConfig, value);

  // Tell a creation that may be running for this room to stop: it checks this between steps and
  // would otherwise pin an HTTPRoute onto a Service that is being deleted right here.
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(name);
    if (it != fRooms.end()) it->second.cancel = true;
  }

  Delete(name);
  {
    std::lock_guard<std::mutex> lock(fMutex);
    fRooms.erase(name);
    fRoomLive.erase(name);
  }
}

// Replays a room's stored session into it once it is ready - this is what brings an idle
// room back holding the file, navigator and drill-down it had. A room that is already in
// use is left alone: the live session always wins.
void NRoomRouter::ReplaySession(const std::string & value, json & payload)
{
  // Always hand back an object: several paths below return without touching the payload (nothing
  // open, nothing stored, the room unreachable), and callers read members out of it - on a null
  // payload that is a thrown type_error, which is not something a request should be able to do.
  payload = json::object();

  const std::string name = NRoomRouter::RoomName(fConfig, value);

  std::string text;
  std::string revision;
  std::string token;
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(name);
    if (it == fRooms.end()) return;
    text     = it->second.snapshot;
    revision = it->second.revision;
    // The router talks to a room with its read-write token: a room that was given tokens
    // refuses everything else, and this replay is just another client to it.
    token = it->second.tokenRw;
  }

  if (text.empty()) return;

  const std::string baseUrl = RoomBaseUrl(revision);
  if (baseUrl.empty()) return;

  json snapshot;
  if (!Ndmspc::NRoomSession::Decode(text, snapshot)) {
    NLogWarning("[room] ignoring an unreadable session snapshot for %s", name.c_str());
    return;
  }

  Ndmspc::NHttpRequest http;
  std::string         error;

  // Ask with the action the snapshot opens with (a group's `open`): the router loads no tools, so it
  // cannot know on its own which action asks "is a session open here".
  std::string probeRoute;
  if (snapshot.contains("actions") && snapshot["actions"].is_array() && !snapshot["actions"].empty()) {
    probeRoute = snapshot["actions"][0].value("name", std::string());
  }

  std::string                       file;
  const Ndmspc::NRoomSession::State state =
      Ndmspc::NRoomSession::Probe(http, baseUrl, file, error, token, probeRoute);
  if (state == Ndmspc::NRoomSession::State::Active) {
    NLogInfo("[room] %s already has '%s' open; keeping the live session", name.c_str(), file.c_str());
    payload["session"] = "live";
    return;
  }
  if (state == Ndmspc::NRoomSession::State::Unreachable) {
    NLogWarning("[room] cannot check %s before restoring its session: %s", name.c_str(), error.c_str());
    payload["restoreError"] = error;
    return;
  }

  if (!Ndmspc::NRoomSession::Restore(http, baseUrl, snapshot, error, token)) {
    NLogError("[room] cannot restore the session of %s: %s", name.c_str(), error.c_str());
    payload["restoreError"] = error;
    return;
  }

  NLogInfo("[room] restored the session of %s", name.c_str());
  payload["restored"] = true;
  payload["session"]  = "restored";
}

// ===========================================================================
//  Creating a room
// ===========================================================================
//
// Creating a room is slow - a Knative Service, its first revision, the HTTPRoute and the session
// replay - and ROOT's THttpServer serves one request at a time, so doing that work on the request
// thread froze the whole router for its duration: a room/list issued during a create came back
// only when the create had finished. The work now runs either on the request thread when the
// caller asked to wait (the historical behaviour, kept for scripts) or on a detached thread, with
// the room's progress published on its registry entry - which is what lets room/list and
// room/status report it, and several rooms be prepared at once.

// Reads the room's registry entry to decide whether its worker may carry on.
NRoomRouter::Abort NRoomRouter::CheckRunning(const std::string & name, int generation) const
{
  std::lock_guard<std::mutex> lock(fMutex);
  const auto                  it = fRooms.find(name);
  if (it == fRooms.end()) return Abort::Gone;
  if (it->second.cancel) return Abort::Cancelled;
  if (it->second.generation != generation) return Abort::Superseded;
  return Abort::None;
}

// Publishes the step a creation is in, for room/list and room/status.
void NRoomRouter::SetPhase(const std::string & name, const char * phase)
{
  std::lock_guard<std::mutex> lock(fMutex);
  const auto                  it = fRooms.find(name);
  if (it != fRooms.end()) it->second.phase = phase;
}

// Records how a creation ended and takes the room out of the preparing state.
void NRoomRouter::EnsureFinish(const std::string & name, const std::string & revision,
                                   const std::string & session, const std::string & error,
                                   const std::string & code)
{
  std::string value, owner, profile, image;
  bool        wasPreparing = false;
  long        elapsedSec   = 0;
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(name);
    if (it == fRooms.end()) return;

    const long now = NdmspcRoomNow();
    wasPreparing = it->second.preparing;
    elapsedSec   = wasPreparing && it->second.startedAt > 0 ? now - it->second.startedAt : 0;
    value        = it->second.value;
    it->second.preparing = false;
    it->second.pendingAt = 0;
    // Only the call that ends the wait stamps when it ended: the background path calls this once to
    // report the room ready and again after the session replay, and the replay must not stretch the
    // creation time a list shows.
    if (wasPreparing) it->second.finishedAt = now;
    if (error.empty()) {
      it->second.phase = "ready";
      it->second.error.clear();
      it->second.code.clear();
      it->second.session = session;
      if (!revision.empty()) it->second.revision = revision;
    }
    else {
      it->second.phase = "failed";
      it->second.error = error;
      it->second.code  = code;
      owner   = it->second.owner;
      profile = it->second.profile;
      image   = it->second.image;
    }
  }

  // One line per creation, with how long it actually took - the phase timeline a "preparing" row is
  // explained by when it seems to lag behind the pod.
  if (wasPreparing) {
    NLogInfo("[room] '%s' %s in %.1fs", value.c_str(), error.empty() ? "is ready" : "could not be created",
             static_cast<double>(elapsedSec));
  }

  // One row per failed creation, whichever path it came from (a waiting call or a background one).
  if (!error.empty()) {
    fStats.RoomEvent("fail", value, owner, profile, image, image.empty() ? "" : NdmspcImageTag(image),
                     NdmspcServerVersion(), "reason=" + code + ";error=" + error);
  }

  // A watching view sees the room come ready (or fail) now, not at the next tick.
  PublishNow();
}

// Records that a creation ended waiting for cluster resources (the scheduler cannot place the pod).
//
// Not a failure: the room's Service is kept, because it is the object the cluster is still trying to
// place the pod for - deleting it would throw away the only thing that can still come up. The room
// leaves the preparing state, so it holds no NDMSPC_ROOM_MAX_PREPARING slot and is no longer treated
// as a creation in flight, and is reported as pending until ConvergePending sees it come up.
void NRoomRouter::EnsurePending(const std::string & name, const std::string & error, const std::string & code)
{
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(name);
    if (it == fRooms.end()) return;

    it->second.preparing  = false;
    it->second.finishedAt = NdmspcRoomNow();
    // When the wait began: what NDMSPC_ROOM_PENDING_TTL counts from, and what a view shows as its age.
    // Recorded in milliseconds so the TTL comparison cannot round a 20ms-old wait up to a second (the
    // reported `pendingSince` is converted back to seconds below).
    it->second.pendingAt  = NdmspcRoomNowMs();
    it->second.phase      = "pending";
    it->second.error      = error;
    it->second.code       = code;
  }
  PublishNow();
}

// Removes a half-created room after a failure, so the next room/open recreates it from scratch.
//
// A creation that failed leaves nothing worth keeping behind: a Service that would only be patched
// into failing again, and - when the failure came after the Service was created - a room whose
// `?<param>=<id>` link would reach it rather than the router, so the link has to go with it. Taking
// both back keeps the room id free to be created cleanly.
//
// The one thing the router must not touch is a name that is not its own, which is exactly what a
// name_conflict reports: Delete reads each object back and refuses anything without the room label.
void NRoomRouter::CleanupFailed(const std::string & name, const std::string & code)
{
  if (code == kNameConflict) return;

  Delete(name);
  NLogInfo("[room] %s could not be created; what it had made was deleted so a later open can create it",
           name.c_str());
}

// Handles a creation that has to stop, leaving nothing behind that it should not.
//
// A room that was closed while it was being created is deleted again (it may be half-created);
// one that a newer request superseded is left entirely to that request's worker.
NRoomRouter::Outcome NRoomRouter::Stopped(const std::string & name, int generation)
{
  if (CheckRunning(name, generation) == Abort::Cancelled) {
    NLogInfo("[room] %s was closed while it was being created", name.c_str());
    Delete(name);
  }

  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(name);
    if (it != fRooms.end() && it->second.generation == generation) {
      it->second.preparing  = false;
      it->second.phase      = "cancelled";
      it->second.finishedAt = NdmspcRoomNow();
    }
  }
  PublishNow();
  return Outcome::Failed;
}

// Finishes a room that was waiting for cluster resources, once the cluster has placed it.
//
// A pending room keeps its Service and nothing else: no HTTPRoute is pinned until a revision is
// ready, because a route pointing at a revision that is not serving would take the room's
// `?<param>=<id>` traffic away from the router and hand it to a room that cannot answer. This is what
// notices the wait is over - room/list and room/status already read the room's Service, so they ask
// here rather than leaving the room pending until someone happens to open it again.
bool NRoomRouter::ConvergePending(const std::string & name, const std::string & value)
{
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(name);
    if (it == fRooms.end() || it->second.phase != "pending") return false;
  }

  std::string revision;
  const auto  response = Request("GET", SvcPath(name));
  if (response.status != 200) return false;

  try {
    const json svc    = json::parse(response.body);
    const json status = svc.value("status", json::object());
    // The same test WaitReady waits on: the controller has observed the spec the router applied and
    // the newest revision is the ready one.
    const int         generation = NdmspcRoomInt(svc.value("metadata", json::object()), "generation");
    const int         observed   = NdmspcRoomInt(status, "observedGeneration");
    const std::string created    = status.value("latestCreatedRevisionName", "");
    const std::string ready      = status.value("latestReadyRevisionName", "");
    if (!(generation > 0 && observed >= generation && !created.empty() && created == ready)) return false;
    revision = ready;
  }
  catch (const std::exception &) {
    return false;
  }

  json        skeleton;
  std::string skeletonError;
  if (!Skeleton(skeleton, skeletonError)) {
    NLogWarning("[room] cannot finish the pending room %s: %s", name.c_str(), skeletonError.c_str());
    return false;
  }

  SetPhase(name, "route");
  std::string routeError;
  std::string routeCode;
  if (!Apply(RouteCollection(), RoutePath(name),
             NRoomRouter::RouteObject(fConfig, name, value, revision, skeleton), routeError, routeCode)) {
    // Still pending: the route is what makes the room reachable, so let the next read try again.
    NLogError("[room] cannot finish the pending room %s: %s", name.c_str(), routeError.c_str());
    SetPhase(name, "pending");
    return false;
  }

  EnsureFinish(name, revision, "", "", "");
  NLogInfo("[room] %s waited for resources and is ready now (%s)", value.c_str(), revision.c_str());
  return true;
}

// Creates (or rolls) one room, publishing its progress as it goes.
//
// Holds no lock across the Kubernetes waits, and stops as soon as the room is closed or a newer
// request for it supersedes this one.
NRoomRouter::Outcome NRoomRouter::EnsureWorker(const std::string & value, int generation,
                                               const std::string & requestedProfile,
                                               const std::string & requestedImage, Replay replay,
                                               bool blockOnReplay, json & payload, std::string & error,
                                               std::string & code)
{
  const NRoomConfig & cfg  = fConfig;
  const std::string        name = NRoomRouter::RoomName(cfg, value);

  // Fails the creation, recording why so that a client can read it back later, and taking back what
  // the attempt had already created (see CleanupFailed - a name_conflict leaves the object alone).
  // `why` carries the stable code when the failure has one (name_conflict, container_error), and
  // stays empty otherwise.
  const auto fail = [&](const std::string & message, const std::string & why = std::string()) {
    error = message;
    code  = why;
    // Take back what the attempt created *before* announcing the failure. EnsureFinish clears
    // `preparing` and publishes the room as failed, and a client waiting for it (WaitFinished, or the
    // view's poll of room/status) treats "not preparing" as "the creation is over": doing the cleanup
    // afterwards left a window in which the room read as failed while its half-created Service was
    // still in the cluster, so room/status reported exists: true for a room that had just been
    // reported as leaving nothing behind. Cleanup can be slow (it reads each object back), which is
    // exactly why the window was hit on a loaded runner and not locally.
    CleanupFailed(name, why);
    EnsureFinish(name, "", "", message, why);
    return Outcome::Failed;
  };

  if (cfg.apiServer.empty()) return fail("not running inside a cluster (KUBERNETES_SERVICE_HOST is unset)");

  if (CheckRunning(name, generation) != Abort::None) return Stopped(name, generation);

  SetPhase(name, "service");
  json skeleton;
  if (!Skeleton(skeleton, error)) return fail(error);

  // The room's size: what this open asked for, or - on an open that names none - whatever the room
  // already runs, so re-opening a room never resizes it behind the caller's back. Only a room that
  // has no profile of its own takes the skeleton's default.
  std::string       profileError;
  const std::string wanted   = requestedProfile.empty() ? RoomProfile(name) : requestedProfile;
  const std::string profile  = NRoomRouter::ProfileName(skeleton, wanted, profileError);
  if (!profileError.empty()) return fail(profileError, kUnknownProfile);
  const json resources = NRoomRouter::ProfileResources(skeleton, profile, profileError);
  if (!profileError.empty()) return fail(profileError, kUnknownProfile);
  SetProfile(name, profile);

  // The image the room runs: the one this call asked for, else the room's own pinned image, else the
  // skeleton's image (a room that has none yet - its first creation). This is what keeps a room on
  // the tag it was created on when the skeleton names a newer one (see "Room image").
  const std::string pinned = RoomImage(name);
  const std::string image  = !requestedImage.empty()
                                 ? requestedImage
                                 : (pinned.empty() ? NdmspcRoomImage(skeleton) : pinned);
  SetImage(name, image);

  const json access  = RoomAccess(name);
  json       service = NRoomRouter::ServiceObject(cfg, name, value, RouterBaseUrl(), access, RoomOwner(name),
                                                  skeleton, profile, resources, image);

  // A room created for a restore is born with its session already on it. A room asks the router for
  // its session as it comes up, and gives up for good when it is told there is nothing stored — so an
  // annotation written once it is ready is too late, and only the live combination would come back
  // (the caller's replay replays actions, not the combination tree). Creating it with the annotation
  // lets the room restore itself, its whole tree included.
  {
    std::string session;
    {
      std::lock_guard<std::mutex> lock(fMutex);
      const auto                  it = fRooms.find(name);
      if (it != fRooms.end()) session = it->second.snapshot;
    }
    if (!session.empty()) service["metadata"]["annotations"][kNRoomStateAnnotation] = session;
  }
  std::string applyCode;
  if (!Apply(SvcCollection(), SvcPath(name), service, error, applyCode)) return fail(error, applyCode);

  // A room that was already on another image **and that somebody is in** has clients on the revision
  // that is about to go: tell it, so they reload onto the new one instead of sitting on a room that is
  // disappearing under them. Only a previous revision that is actually running has anybody to tell, and
  // the request is not free: a revision is a Knative Service of its own, so asking a scaled-to-zero one
  // anything starts its pod - a second revision running beside the new one, holding the resources the
  // new room needs. An idle room (the only kind that is rolled on entry) is therefore rolled without
  // ever waking what it leaves behind. Off the request path, like the router's other writes, and
  // best-effort by design - the revision still serves at this moment (that is what makes the window),
  // and one already gone cannot be told anything: the socket dropping says the same thing, less politely.
  if (!pinned.empty() && pinned != image) {
    NRoomState previous;
    {
      std::lock_guard<std::mutex> lock(fMutex);
      const auto                  it = fRooms.find(name);
      if (it != fRooms.end()) previous = it->second;
    }
    if (!previous.revision.empty() && RoomInUse(previous)) {
      const std::string revision = previous.revision;
      const auto        token    = access["rw"].is_string() ? access["rw"].get<std::string>() : std::string();
      auto              done     = std::make_shared<std::atomic<bool>>(false);
      SpawnWorker(name, std::thread([this, revision, image, token, done]() {
                    Ndmspc::NHttpRequest http;
                    std::string          reloadError;
                    if (!Ndmspc::NRoomSession::Reload(http, RoomBaseUrl(revision), image, reloadError, token)) {
                      NLogInfo("[room] the replaced revision could not tell its clients to reload: %s",
                               reloadError.c_str());
                    }
                    done->store(true);
                  }),
                  done);
    }
  }

  // Closed while the Service was being created: the room is gone for good, so take the Service
  // back out rather than leaving one nothing else will ever clean up.
  if (CheckRunning(name, generation) == Abort::Gone) {
    Request("DELETE", SvcPath(name));
    return Stopped(name, generation);
  }

  SetPhase(name, "ready");
  std::string revision;
  // The wait fills in the code as well: it is the one step that can tell "waiting for resources" from
  // a plain timeout, and the reason has to reach the client either way.
  const Wait wait = WaitReady(name, revision, error, code);
  if (wait == Wait::Aborted) return Stopped(name, generation);
  if (wait == Wait::Pending) {
    // The cluster has no room for the pod right now. Not a failure: the Service stays, and the room
    // is reported as pending until the cluster places it (see ConvergePending).
    EnsurePending(name, error, code);
    payload["room"]     = value;
    payload["name"]     = name;
    payload["revision"] = revision;
    payload["param"]    = cfg.param;
    payload["url"]      = NRoomRouter::ClientUrl(cfg, value, access.value("rw", ""));
    payload["access"]   = access;
    if (const std::string owner = RoomOwner(name); !owner.empty()) payload["owner"] = owner;
    if (!profile.empty()) payload["profile"] = profile;
    if (!image.empty()) {
      payload["image"]    = image;
      payload["imageTag"] = NdmspcImageTag(image);
    }
    payload["ttl"]      = cfg.idleTtlSec;
    payload["state"]    = "pending";
    payload["phase"]    = "pending";
    payload["code"]     = code;
    payload["error"]    = error;
    return Outcome::Pending;
  }
  if (wait == Wait::Failed) {
    // Cleanup first: EnsureFinish is what makes the failure observable (it clears `preparing` and
    // publishes), so deleting afterwards would expose a failed room whose objects still exist.
    CleanupFailed(name, code);
    EnsureFinish(name, "", "", error, code);
    return Outcome::Failed;
  }

  if (CheckRunning(name, generation) != Abort::None) return Stopped(name, generation);

  SetPhase(name, "route");
  const json route = NRoomRouter::RouteObject(cfg, name, value, revision, skeleton);
  if (!Apply(RouteCollection(), RoutePath(name), route, error, applyCode)) return fail(error, applyCode);

  // Publish the room before replaying its session: the replay talks to the room, so by then the
  // registry entry has to describe a room that exists.
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(name);
    if (it == fRooms.end() || it->second.cancel || it->second.generation != generation) {
      return Stopped(name, generation);
    }
    it->second.name     = name;
    it->second.value    = value;
    it->second.revision = revision;
    it->second.lastSeen = NdmspcRoomNow();
  }

  // An object either way: with no replay nothing fills it, and the members are read below.
  json session = json::object();
  if (replay == Replay::Stored) {
    // A waiting caller (room/open with wait=true) gets the session in its answer, so the replay runs
    // before the room is reported ready. The background path (the view's wait=false) does not wait:
    // the room asks the router for its session as it comes up on its first request, so reporting it
    // ready here and replaying after keeps `preparing` down to the pod/revision readiness.
    if (!blockOnReplay) EnsureFinish(name, revision, "", std::string(), std::string());
    else SetPhase(name, "restore");
    ReplaySession(value, session);
  }

  EnsureFinish(name, revision, session.value("session", std::string()), "", std::string());

  payload["room"]     = value;
  payload["name"]     = name;
  payload["revision"] = revision;
  payload["param"]    = cfg.param;
  payload["url"]      = NRoomRouter::ClientUrl(cfg, value, access.value("rw", ""));
  payload["access"]   = access;
  if (const std::string owner = RoomOwner(name); !owner.empty()) payload["owner"] = owner;
  if (!profile.empty()) payload["profile"] = profile;
  if (!image.empty()) {
    payload["image"]    = image;
    payload["imageTag"] = NdmspcImageTag(image);
  }
  payload["ttl"]      = cfg.idleTtlSec;
  payload["state"]    = "ready";
  if (session.contains("session")) payload["session"] = session["session"];
  return Outcome::Ready;
}

// Starts creating (or rolling) a room, and reports what the client can act on.
//
// value  Room id chosen by the client.
// wait   kTRUE keeps the blocking answer - the call returns once the room is ready; kFALSE registers
//        the room as preparing and returns at once, leaving the work to a detached thread so the
//        router keeps serving every other request meanwhile.
// replay Whether the room's stored session is replayed once it is up.
// payload Receives the room's state and, once it is ready, its URL.
// error  Actionable reason when the room failed, or the scheduler's message while it waits for room.
NRoomRouter::Outcome NRoomRouter::EnsureStart(const std::string & value, const std::string & profile,
                                              const std::string & image, bool wait, Replay replay, json & payload,
                                              std::string & error, std::string & code)
{
  const NRoomConfig & cfg  = fConfig;
  const std::string        name = NRoomRouter::RoomName(cfg, value);
  if (cfg.apiServer.empty()) {
    error = "not running inside a cluster (KUBERNETES_SERVICE_HOST is unset)";
    return Outcome::Failed;
  }

  int         generation = 0;
  long        startedAt  = 0;
  std::string tokenRw;
  std::string tokenRo;
  {
    std::lock_guard<std::mutex> lock(fMutex);
    NRoomState &           state = fRooms[name];
    state.name                        = name;
    state.value                       = value;
    state.lastSeen                    = NdmspcRoomNow();

    // Minted once, when the room is first asked for, and kept for its whole life (and read back
    // from the Service after a router restart): a link that was handed out has to keep working.
    if (state.tokenRw.empty()) state.tokenRw = NRoomRouter::NewRoomToken();
    if (state.tokenRo.empty()) state.tokenRo = NRoomRouter::NewRoomToken();
    tokenRw = state.tokenRw;
    tokenRo = state.tokenRo;

    if (state.preparing) {
      // Already being prepared: report where it stands rather than starting a second worker.
      payload["room"]      = value;
      payload["name"]      = name;
      payload["revision"]  = state.revision;
      payload["param"]     = cfg.param;
      payload["url"]       = NRoomRouter::ClientUrl(cfg, value, state.tokenRw);
      payload["access"]    = NRoomRouter::AccessJson(state.tokenRw, state.tokenRo);
      if (!state.owner.empty()) payload["owner"] = state.owner;
      // What this open asked for, so a client can say what the room is being created as.
      if (!profile.empty()) payload["profile"] = profile;
      const std::string shownImage = !image.empty() ? image : state.image;
      if (!shownImage.empty()) {
        payload["image"]    = shownImage;
        payload["imageTag"] = NdmspcImageTag(shownImage);
      }
      payload["ttl"]       = cfg.idleTtlSec;
      payload["state"]     = "preparing";
      payload["phase"]     = state.phase;
      payload["startedAt"] = state.startedAt;
      if (!state.error.empty()) payload["error"] = state.error;
      if (!state.code.empty()) payload["code"] = state.code;
      return Outcome::Preparing;
    }

    if (cfg.maxPreparing > 0) {
      // Rooms waiting for cluster resources hold the same kind of work as a creation: a Service the
      // cluster keeps trying to place, and a background check on every read. Counting only `preparing`
      // let a full cluster accumulate them without bound.
      int busy = 0;
      for (const auto & entry : fRooms) {
        if (entry.first == name) continue; // re-opening a room that is already waiting is not new work
        if (entry.second.preparing || entry.second.phase == "pending") ++busy;
      }
      if (busy >= cfg.maxPreparing) {
        // Bounded on purpose: every creation polls the cluster API, and the point of running them
        // off the request path is to keep the router responsive, not to accept unbounded work.
        error = std::to_string(busy) + " rooms are already being created or waiting for cluster resources "
                                      "- close one, or try again when the cluster has room";
        code  = kNoCapacity;
        return Outcome::Failed;
      }
    }

    state.preparing  = true;
    state.phase      = "service";
    state.error.clear();
    state.code.clear();
    state.cancel     = false;
    state.startedAt  = NdmspcRoomNow();
    state.finishedAt = 0;
    state.generation += 1;
    generation = state.generation;
    startedAt  = state.startedAt;
  }

  if (wait) return EnsureWorker(value, generation, profile, image, replay, /*blockOnReplay=*/true, payload, error, code);

  const std::string shownImage = !image.empty() ? image : RoomImage(name);
  payload["room"]      = value;
  payload["name"]      = name;
  payload["param"]     = cfg.param;
  payload["url"]       = NRoomRouter::ClientUrl(cfg, value, tokenRw);
  payload["access"]    = NRoomRouter::AccessJson(tokenRw, tokenRo);
  if (const std::string owner = RoomOwner(name); !owner.empty()) payload["owner"] = owner;
  if (!profile.empty()) payload["profile"] = profile;
  if (!shownImage.empty()) {
    payload["image"]    = shownImage;
    payload["imageTag"] = NdmspcImageTag(shownImage);
  }
  payload["ttl"]       = cfg.idleTtlSec;
  payload["state"]     = "preparing";
  payload["phase"]     = "service";
  payload["startedAt"] = startedAt;
  NLogInfo("[room] creating '%s' in the background", value.c_str());

  // The worker owns the room from here: it publishes the phase and the outcome on the registry
  // entry, which is what room/list and room/status report to every other client.
  ReapWorkers();
  auto done = std::make_shared<std::atomic<bool>>(false);
  SpawnWorker(value, std::thread([this, value, generation, profile, image, replay, done]() {
                json        result;
                std::string failure;
                std::string code;
                try {
                  const Outcome outcome =
                      EnsureWorker(value, generation, profile, image, replay, /*blockOnReplay=*/false, result,
                                   failure, code);
                  if (outcome == Outcome::Failed && !failure.empty()) {
                    NLogError("[room] '%s' could not be created: %s", value.c_str(), failure.c_str());
                  }
                }
                catch (const std::exception & e) {
                  // An exception escaping this thread would terminate the router, and there is no
                  // caller left to hand it to: report it on the room instead.
                  NLogError("[room] '%s' failed while it was being created: %s", value.c_str(), e.what());
                  const std::string name = NRoomRouter::RoomName(fConfig, value);
                  // Same order as the other failure paths: clean up before making it observable.
                  CleanupFailed(name, std::string());
                  EnsureFinish(name, "", "", e.what(), std::string());
                }
                done->store(true);
              }),
              done);
  return Outcome::Preparing;
}

// Whether this request wants to wait for the room: body "wait", query "wait", or the NDMSPC_ROOM_WAIT
// default.
bool NRoomRouter::WaitFlag(const NRoomConfig & cfg, const json & in)
{
  if (in.is_object()) {
    if (in.contains("wait")) {
      if (in["wait"].is_boolean()) return in["wait"].get<bool>();
      if (in["wait"].is_number_integer()) return in["wait"].get<int>() != 0;
      if (in["wait"].is_string()) return NRoomConfig::ParseBool(in["wait"].get<std::string>(), cfg.waitDefault);
    }
    if (in.contains("_query") && in["_query"].is_string()) {
      const auto params = NRoomRouter::ParseQuery(in["_query"].get<std::string>());
      const auto it     = params.find("wait");
      if (it != params.end()) return NRoomConfig::ParseBool(it->second, cfg.waitDefault);
    }
  }
  return cfg.waitDefault;
}

// Whether a restore should replace the rooms it names: body "replace", or the query's.
//
// Off by default, and deliberately so: a restore is additive, and a room that already has a file open
// keeps it. Saying `replace` is what asks for the document's session to win instead - the room is
// deleted and created again, so it comes back holding what the document says rather than what it was
// left holding.
bool NRoomRouter::ReplaceFlag(const json & in)
{
  if (in.is_object()) {
    if (in.contains("replace")) {
      if (in["replace"].is_boolean()) return in["replace"].get<bool>();
      if (in["replace"].is_number_integer()) return in["replace"].get<int>() != 0;
      if (in["replace"].is_string()) return NRoomConfig::ParseBool(in["replace"].get<std::string>(), false);
    }
    if (in.contains("_query") && in["_query"].is_string()) {
      const auto params = NRoomRouter::ParseQuery(in["_query"].get<std::string>());
      const auto it     = params.find("replace");
      if (it != params.end()) return NRoomConfig::ParseBool(it->second, false);
    }
  }
  return false;
}

// Whether the router knows this room: it is in the registry - ensured, being prepared, or adopted.
//
// Deliberately cheap and registry-only: this is asked on every websocket upgrade, and the answer
// only has to be good enough to tell a client that its room is not there.
bool NRoomRouter::Tracked(const std::string & value) const
{
  const std::string name = NRoomRouter::RoomName(fConfig, value);
  std::lock_guard<std::mutex> lock(fMutex);
  return fRooms.find(name) != fRooms.end();
}

// The websocket policy of the router (gNdmspcWsConnectFilter).
//
// With rooms enabled this server is the router, and it serves no session of its own: a websocket
// that arrives here either forgot its ?room=<id> or names a room that does not exist - a connection
// for a room the router knows is routed to that room's pod by the gateway. Answering it would hand
// the client an empty session, so it is refused; the client sees a failed handshake (HTTP has no
// room for a body there) and the reason goes to the log.
std::string NRoomRouter::RoomParameter(const std::string & query, const std::string & param)
{
  const auto params = NRoomRouter::ParseQuery(query);
  const auto it     = params.find(param);
  return (it == params.end()) ? std::string() : it->second;
}

// The error a pod the scheduler cannot place produces, in the scheduler's own words.
std::string NRoomRouter::UnschedulableError(const std::string & reason)
{
  return "the cluster cannot schedule the room's pod: " + reason +
         " - free capacity, or lower the room's requests in its skeleton";
}

// Runs one room action's handler and answers its `out` (or null when it did not succeed), so a pushed
// payload is exactly the answer the same request would get - filtering, live state and all.
static json RunRoomHandler(const std::string & route, const json & extra, const NRequestIdentity & identity)
{
  if (gNHttpServer == nullptr) return json();

  const auto handlers = gNHttpServer->GetHttpHandlers();
  const auto it       = handlers.find(route);
  if (it == handlers.end() || it->second == nullptr) return json();

  json in = json::object();
  if (!identity.Empty()) in["_identity"] = identity.ToJson();
  if (extra.is_object()) {
    for (const auto & member : extra.items()) in[member.key()] = member.value();
  }

  json                             out = json::object();
  json                             wsOut = json::object();
  std::map<std::string, TObject *> objects;
  it->second("GET", in, out, wsOut, objects);
  if (out.value("result", std::string()) != "success") return json();
  return out;
}

// A topic names something a view can watch: the rooms list, or one room's session. The argument (the
// room id for `room/<id>`) comes back through `argument`; an unknown topic is refused.
static bool ParseTopic(const std::string & topic, std::string & argument)
{
  argument.clear();
  if (topic == "rooms") return true;
  if (topic.rfind("room/", 0) == 0 && topic.size() > 5) {
    argument = topic.substr(5);
    return true;
  }
  return false;
}

// The event a topic's pushes carry: one word a client can dispatch on (`rooms`, `room`).
static std::string TopicEvent(const std::string & topic)
{
  const auto slash = topic.find('/');
  return slash == std::string::npos ? topic : topic.substr(0, slash);
}

/// How many topics one socket may watch: a view shows the list and one room, so this is generous - it
/// only stops a client asking for a topic per row, each of which costs a payload per tick.
static const std::size_t kMaxWatchTopics = 32;

// Sets what a connection watches: the topics it named are the ones it watches, so a topic left out
// stops being pushed and its copy is forgotten - coming back to it is not mistaken for "already sent".
void NRoomRouter::WatchTopics(long wsId, const std::vector<std::string> & topics, const NRequestIdentity & identity)
{
  if (wsId == 0 || fConfig.watchIntervalSec <= 0) return;

  std::vector<std::string> wanted;
  for (const std::string & topic : topics) {
    std::string argument;
    if (ParseTopic(topic, argument)) wanted.push_back(topic);
  }
  if (wanted.size() > kMaxWatchTopics) wanted.resize(kMaxWatchTopics);

  {
    std::lock_guard<std::mutex> lock(fWatchMutex);
    for (auto & entry : fWatchers) {
      if (entry.second.erase(wsId) > 0) fPushed[entry.first].erase(wsId);
    }
    for (const std::string & topic : wanted) fWatchers[topic][wsId] = identity;
  }
  // What it has just asked to see is sent at once rather than at the next tick.
  PublishNow();
}

// ndmspc/room/watch: sets what the calling socket watches (see the header). The one subscription call
// - a view sends the topics it is showing, and the router replaces what that socket is pushed.
void NRoomRouter::HandleWatch(const std::string & method, json & in, json & out)
{
  NoteUi(in);
  if (method.find("POST") == std::string::npos) {
    out["result"] = "failure";
    out["error"]  = "Unsupported HTTP method for room/watch";
    return;
  }

  const long wsId = in.is_object() && in.contains("_ws") && in["_ws"].is_number() ? in["_ws"].get<long>() : 0;
  if (wsId == 0) {
    out["result"] = "failure";
    out["error"]  = "room/watch is asked for over a websocket";
    return;
  }
  if (fConfig.watchIntervalSec <= 0) {
    out["result"] = "failure";
    out["code"]   = "watching_off";
    out["error"]  = "this router serves no pushes (NDMSPC_ROOM_WATCH_INTERVAL=0)";
    return;
  }

  std::vector<std::string> topics;
  const json               wanted = NdmspcRoomMember(in, "topics");
  if (wanted.is_array()) {
    for (const auto & topic : wanted) {
      if (!topic.is_string()) continue;
      std::string argument;
      if (!ParseTopic(topic.get<std::string>(), argument)) continue; // an unknown topic is not taken
      topics.push_back(topic.get<std::string>());
    }
  }
  if (topics.size() > kMaxWatchTopics) topics.resize(kMaxWatchTopics);

  WatchTopics(wsId, topics, RequestIdentity(in));

  // What comes back is what the socket watches, so a client can tell a topic it mistyped from one the
  // router took.
  out["result"]            = "success";
  out["payload"]["topics"] = topics;
}

// The rooms list as one caller sees it (see the header).
json NRoomRouter::RoomsPayload(const NRequestIdentity & identity)
{
  // `_brief`: a push reports the registry only, so it is cheap and its `ready` arrives at once. A
  // client that wants the live cluster view asks for the list itself.
  return RunRoomHandler("ndmspc/room/list", json{{"_brief", true}}, identity);
}

// The fan-out core, without sockets (see the declaration in the header).
std::map<long, std::string> NdmspcRoomFanOut(const std::string &                     event,
                                             const std::map<long, NRequestIdentity> & watchers,
                                             const std::vector<ULong_t> &            connected,
                                             const std::map<long, std::string> &     previous,
                                             const std::function<json(const NRequestIdentity &)> & build,
                                             const std::function<void(long, const std::string &)> & send)
{
  std::map<std::string, json> byIdentity; // the payload per distinct caller, built once for the tick
  std::map<long, std::string> next;

  for (const auto & watcher : watchers) {
    const long wsId = watcher.first;
    if (std::find(connected.begin(), connected.end(), static_cast<ULong_t>(wsId)) == connected.end()) {
      continue; // gone: left out of `next`, so it is dropped below
    }

    const std::string key = watcher.second.ToJson().dump();
    auto              it  = byIdentity.find(key);
    if (it == byIdentity.end()) it = byIdentity.emplace(key, build(watcher.second)).first;

    std::string last;
    const auto  seen = previous.find(wsId);
    if (seen != previous.end()) last = seen->second;

    // A payload that could not be built this tick (the read failed) is no reason to forget the watcher:
    // keep it, and its copy, so it is served again once the read works.
    next[wsId] = last;
    if (it->second.is_null()) continue;

    const std::string text = it->second.dump();
    if (text == last) continue;

    next[wsId] = text;
    send(wsId, json{{"event", event}, {"payload", it->second}}.dump());
  }

  return next;
}

// Pushes every watched topic to the watchers whose copy of it changed - one payload per distinct caller
// per topic per tick, one message per watcher whose copy actually changed (see NdmspcRoomFanOut).
//
// A connection that is no longer there is forgotten, so a reused id starts fresh rather than being
// treated as somebody who already has the topic.
void NRoomRouter::PublishTopics()
{
  if (fConfig.watchIntervalSec <= 0 || gNHttpServer == nullptr) return;

  NWsHandler * sockets = gNHttpServer->GetWebSocketHandler();
  if (sockets == nullptr) return;

  std::map<std::string, std::map<long, NRequestIdentity>> topics;
  std::map<std::string, std::map<long, std::string>>      previous;
  {
    std::lock_guard<std::mutex> lock(fWatchMutex);
    topics   = fWatchers;
    previous = fPushed;
  }
  if (topics.empty()) return;

  const auto connected = sockets->ConnectedIds();

  std::map<std::string, std::map<long, std::string>> sent;
  for (const auto & entry : topics) {
    const std::string & topic = entry.first;
    std::string         argument;
    if (!ParseTopic(topic, argument)) continue; // an unknown topic is not built (nor kept)

    const auto seen = previous.find(topic);
    sent[topic]     = NdmspcRoomFanOut(
        TopicEvent(topic), entry.second, connected,
        seen == previous.end() ? std::map<long, std::string>() : seen->second,
        [this, argument](const NRequestIdentity & identity) {
          // `rooms` is the list; `room/<id>` is that room's session, which is what a backup stores for it
          // (an in-memory read of the registry, so a watched room costs no cluster call).
          return argument.empty() ? RoomsPayload(identity)
                                  : RunRoomHandler("ndmspc/room/backup", json{{"room", argument}}, identity);
        },
        [sockets](long wsId, const std::string & text) { sockets->SendTo(static_cast<ULong_t>(wsId), text); });
  }

  std::lock_guard<std::mutex> lock(fWatchMutex);
  fPushed = sent;
  // A socket that is gone is left out of every topic's result, so a topic with nothing left is dropped
  // (the socket comes back when it asks again).
  for (auto it = fWatchers.begin(); it != fWatchers.end();) {
    const auto sentTopic = fPushed.find(it->first);
    it = (sentTopic == fPushed.end() || sentTopic->second.empty()) ? fWatchers.erase(it) : std::next(it);
  }
}

// Asks the publish thread to publish now, so an action (or a new watch) reaches a watching view at
// once (see the header). It only raises a flag - the reads and the sends stay on that thread.
void NRoomRouter::PublishNow()
{
  if (fConfig.watchIntervalSec <= 0) return; // nothing watches, so nothing to wake
  fPublishNow.store(true);
}

// The publish loop: every watched topic is pushed on its own interval, so a view that watches does not
// poll.
//
// Runs on a thread of its own (ROOT's server serves one request at a time, and this is work no request
// asked for), sleeps in short steps so the router waiting for it on the way out is not held up, and
// does nothing at all when nobody is watching. An action that asked to publish (PublishNow) cuts the
// sleep short, so a create, a delete or a new watch is not left waiting for the tick.
void NRoomRouter::PublishLoop()
{
  while (!fWatchStop.load()) {
    fPublishNow.store(false);
    PublishTopics();
    for (int i = 0; i < fConfig.watchIntervalSec * 10 && !fWatchStop.load(); ++i) {
      if (fPublishNow.load()) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }
}

bool NRoomRouter::WsConnect(const std::string & query) const
{
  // A socket that asks for the rooms list is a watcher, not a room: the router pushes room/list's own
  // answer to it (see PublishRooms), which is what lets a rooms view stop polling. It carries no room,
  // and is served nothing but those pushes - the router has no session of its own to hand it.
  const auto params = NRoomRouter::ParseQuery(query);
  const auto rooms  = params.find("rooms");
  if (rooms != params.end() && NRoomConfig::ParseBool(rooms->second, false)) return kTRUE;

  const std::string room = NRoomRouter::RoomParameter(query, fConfig.param);

  if (room.empty()) {
    NLogWarning("[room] refusing a websocket without ?%s=<id>: rooms are served by their own pod - "
                "open the room first (room/open)", fConfig.param.c_str());
    return kFALSE;
  }
  if (!Tracked(room)) {
    NLogWarning("[room] refusing a websocket for room '%s': the router is not tracking it - open it "
                "first (room/open)", room.c_str());
    return kFALSE;
  }
  return kTRUE;
}

std::string NRoomRouter::RequestId(json & in) const
{
  if (in.contains("room") && in["room"].is_string()) return in["room"].get<std::string>();
  if (in.contains("_query") && in["_query"].is_string()) {
    const auto params = NRoomRouter::ParseQuery(in["_query"].get<std::string>());
    const auto it     = params.find(fConfig.param);
    if (it != params.end()) return it->second;
    const auto legacy = params.find("room");
    if (legacy != params.end()) return legacy->second;
  }
  return {};
}

void NRoomRouter::Touch(const std::string & name)
{
  const long now = NdmspcRoomNow();
  long       store = 0;
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(name);
    if (it == fRooms.end()) return;
    it->second.lastSeen = now;

    // A failed room has no Service of ours to write to: the name is either somebody else's (see
    // kNameConflict) or one this router took back (see CleanupFailed). Either way there is no clock
    // worth keeping, and annotating would touch an object the router does not own.
    if (it->second.phase == "failed") return;

    // What is stored is what a restart has to find (see kNRoomSeenAnnotation). Written when the two
    // have drifted far enough to matter rather than on every read: this runs on the read path.
    const long interval = SeenStoreSeconds(fConfig.idleTtlSec);
    if (interval <= 0 || now - it->second.seenStoredAt < interval) return;
    it->second.seenStoredAt = now;
    store                   = now;
  }

  // Off the request path: the caller is answering a room list and must not wait on the cluster.
  auto done = std::make_shared<std::atomic<bool>>(false);
  SpawnWorker(name,
              std::thread([this, name, store, done]() {
                std::string error;
                if (!Annotate(name, kNRoomSeenAnnotation, std::to_string(store), error)) {
                  NLogInfo("[room] cannot store when %s was last wanted: %s", name.c_str(), error.c_str());
                }
                done->store(true);
              }),
              done);
}

// ===========================================================================
//  Handlers
// ===========================================================================

// ===========================================================================
//  The cluster
// ===========================================================================

/**
 * @brief Reads a file, trimming the trailing newline (the ServiceAccount token and CA bundle).
 * @param path File to read.
 * @return The file's contents, or "" when it cannot be opened.
 */
static std::string NRoomReadFile(const std::string & path)
{
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) return {};
  std::ostringstream ss;
  ss << in.rdbuf();
  std::string data = ss.str();
  while (!data.empty() && (data.back() == '\n' || data.back() == '\r')) data.pop_back();
  return data;
}

NHttpResponse NRoomClusterClient::Request(const std::string & method, const std::string & path,
                                          const std::string & body, const std::string & contentType)
{
  std::map<std::string, std::string> headers;
  headers["Authorization"] = "Bearer " + NRoomReadFile(fConfig.tokenFile);
  headers["Accept"]        = "application/json";
  headers["Content-Type"]  = contentType;

  // Never let a transport failure escape as an exception: the HTTP handler has no outer catch, so
  // a throw would abort the response and return nothing. status -1 marks "no HTTP response", with
  // the reason in body.
  try {
    Ndmspc::NHttpRequest http;
    return http.request(method, fConfig.apiServer + path, body, headers, "", "", "", fConfig.caFile, "", false);
  }
  catch (const std::exception & e) {
    Ndmspc::NHttpResponse failure;
    failure.status = -1;
    failure.body   = std::string("transport error: ") + e.what();
    NLogError("[room] %s %s failed: %s", method.c_str(), path.c_str(), e.what());
    return failure;
  }
}

// ===========================================================================
//  The router
// ===========================================================================

NRoomRouter::NRoomRouter()
    : fConfig(NRoomConfig::FromEnv()), fRouterId(NRoomInstanceId()),
      fCluster(std::make_shared<NRoomClusterClient>(fConfig)), fStats(NRoomStatsConfig::FromEnv())
{
}

NRoomRouter::NRoomRouter(NRoomConfig config, std::shared_ptr<IRoomCluster> cluster)
    : fConfig(std::move(config)), fRouterId(NRoomInstanceId()), fCluster(std::move(cluster))
{
}

NRoomRouter::~NRoomRouter()
{
  // The watch thread is asked to stop first: it talks to the server, which is going away too.
  fWatchStop.store(true);
  if (fWatchThread.joinable()) fWatchThread.join();
  StopWorkers();
}

NRoomRouter & NRoomRouter::Instance()
{
  static NRoomRouter router;
  return router;
}

void NRoomRouter::SpawnWorker(const std::string & room, std::thread thread, std::shared_ptr<std::atomic<bool>> done)
{
  std::lock_guard<std::mutex> lock(fWorkerMutex);
  fWorkers.push_back(Worker{room, std::move(thread), std::move(done)});
}

void NRoomRouter::ReapWorkers(bool all)
{
  std::lock_guard<std::mutex> lock(fWorkerMutex);
  for (auto it = fWorkers.begin(); it != fWorkers.end();) {
    if (!all && (it->done == nullptr || !it->done->load())) {
      ++it;
      continue;
    }
    if (it->thread.joinable()) it->thread.join();
    it = fWorkers.erase(it);
  }
}

void NRoomRouter::StopWorkers()
{
  {
    std::lock_guard<std::mutex> lock(fMutex);
    for (auto & entry : fRooms) entry.second.cancel = true;
  }
  ReapWorkers(true);
}

int NRoomRouter::Workers() const
{
  std::lock_guard<std::mutex> lock(fWorkerMutex);
  int                         running = 0;
  for (const auto & worker : fWorkers) {
    // A finished worker is still tracked until it is reaped; only the running ones matter here.
    if (worker.done == nullptr || !worker.done->load()) ++running;
  }
  return running;
}

/**
 * @brief The websocket policy handed to the server: the process's router decides.
 * @param query The upgrade request's query string.
 * @return kTRUE when the router accepts the upgrade.
 */
static Bool_t NdmspcRoomWsFilter(const std::string & query)
{
  return NRoomRouter::Instance().WsConnect(query) ? kTRUE : kFALSE;
}

std::map<std::string, NRoomState> NRoomRouter::Rooms() const
{
  std::lock_guard<std::mutex> lock(fMutex);
  return fRooms;
}

bool NRoomRouter::Preparing(const std::string & value) const
{
  std::lock_guard<std::mutex> lock(fMutex);
  const auto                  it = fRooms.find(RoomName(fConfig, value));
  return it != fRooms.end() && it->second.preparing;
}

int NRoomRouter::PreparingCount() const
{
  std::lock_guard<std::mutex> lock(fMutex);
  int                         count = 0;
  for (const auto & entry : fRooms) {
    if (entry.second.preparing) ++count;
  }
  return count;
}

bool NRoomRouter::KubernetesAvailable(std::string * reason)
{
  // Rooms are a Kubernetes feature: the router creates Knative Services and HTTPRoutes through the
  // in-cluster API, and the API server comes from KUBERNETES_SERVICE_HOST/PORT - the same environment
  // that tells the router it is running in a cluster at all (see NRoomConfig::FromEnv).
  if (!NRoomConfig::FromEnv().apiServer.empty()) return true;
  if (reason != nullptr) {
    *reason = "rooms are supported only inside Kubernetes "
              "(KUBERNETES_SERVICE_HOST is not set). Start without rooms "
              "(--rooms false / NDMSPC_ROOMS unset) or run in a cluster.";
  }
  return false;
}

bool NRoomRouter::Register(NHttpServer * server)
{
  // Say why and refuse instead of serving /api/ndmspc/room/* actions that would all fail.
  std::string reason;
  if (!KubernetesAvailable(&reason)) {
    NLogError("[room] %s", reason.c_str());
    return false;
  }

  // The policy is process-wide for now; the handler asks this router (see NRoomRouter.h).
  NHttpServer * http = server != nullptr ? server : Ndmspc::gNHttpServer;
  if (http != nullptr && fStats.Public()) {
    // The landing page reads the aggregate summary before anybody signs in; it carries no
    // usernames, which is what NDMSPC_STATS_PUBLIC opts into.
    http->AddPublicAction("ndmspc/stats/summary");
  }

  auto & handlers = *(Ndmspc::gNdmspcHttpHandlers);

  // This server is the router, and it is not a client endpoint: a websocket must name a room the
  // router knows, or ask for the rooms list (see NdmspcRoomWsConnectFilter). A server without rooms
  // leaves this unset and keeps accepting every websocket.
  Ndmspc::gNdmspcWsConnectFilter = NdmspcRoomWsFilter;

  // The watched topics are pushed on a thread of its own (NDMSPC_ROOM_WATCH_INTERVAL): a view that
  // watches does not have to poll, and none of that work is on the request path.
  if (fConfig.watchIntervalSec > 0 && !fWatchThread.joinable()) {
    fWatchStop.store(false);
    fWatchThread = std::thread([this]() { PublishLoop(); });
  }

  Ndmspc::RegisterMcpTool("ndmspc/room/open", {
      .description = "Ensure a room exists (one Knative Service per room) and return the URL that "
                     "serves it. POST/GET with 'room' in the body. With wait=false the call returns "
                     "at once with state=preparing and the room is created in the background - poll "
                     "ndmspc/room/status or room/list for the outcome. 'profile' picks one of the room "
                     "skeleton's sizes (see room/list for the ones this deployment offers); without "
                     "it a room keeps the size it already has, and a new one takes the skeleton's "
                     "default.",
      .methods     = {"GET", "POST"},
      .inputSchema = {{"properties",
                       {{"room", {{"type", "string"}, {"description", "Room id (any client-chosen string)."}}},
                        {"profile",
                         {{"type", "string"},
                          {"description", "Room skeleton profile to create (or resize) the room at, e.g. "
                                          "small; defaults to the room's own, or the skeleton's "
                                          "defaultProfile."}}},
                        {"wait",
                         {{"type", "boolean"},
                          {"description", "Wait for the room to be ready before answering (default true); "
                                          "false starts the creation in the background."}}}},
                       }},
  });
  Ndmspc::RegisterMcpTool("ndmspc/room/status", {
      .description = "Report whether a room is known to the router, its current revision, and - while "
                     "it is being created - where that creation is (state=preparing with "
                     "phase=service|ready|route|restore), or state=failed with the reason.",
      .methods     = {"GET"},
      .inputSchema = {{"properties", {{"room", {{"type", "string"}}}}}},
  });
  Ndmspc::RegisterMcpTool("ndmspc/room/upgrade", {
      .description = "Roll one room onto a chosen image tag - a newer one to upgrade, an older one to "
                     "revert. 'tag' is one the deployment offers (room/list reports them as "
                     "imageTags, with currentTag being the deployment's own); without it the room is "
                     "rolled onto the current tag. Or pass 'image', a full image reference the room has "
                     "run before (one of the images room/status reports as versions) - the way to roll "
                     "back to a version the tag list does not reach. A room somebody is in is refused "
                     "with code=in_use unless force=true. With wait=false the roll runs in the "
                     "background (the default); poll room/status or room/list for the outcome. Pass "
                     "autoUpdate to say what the room does next: false locks it to what it is rolled "
                     "onto, true lets it follow the deployment on entry (room/list reports the room's "
                     "own answer as autoUpdate); without it the room keeps what it had.",
      .methods     = {"POST"},
      .inputSchema = {{"properties",
                       {{"room", {{"type", "string"}, {"description", "Room id."}}},
                        {"tag",
                         {{"type", "string"},
                          {"description", "Image tag to roll the room onto (see room/list's imageTags); "
                                          "defaults to the deployment's current tag."}}},
                        {"image",
                         {{"type", "string"},
                          {"description", "Full image reference to roll the room onto; must be one the "
                                          "room has run (see room/status's versions) or the skeleton's."}}},
                        {"force",
                         {{"type", "boolean"},
                          {"description", "Roll the room even while somebody is in it (default false)."}}},
                        {"wait",
                         {{"type", "boolean"},
                          {"description", "Wait for the new revision before answering (default true); "
                                          "false returns at once with state=preparing."}}},
                        {"autoUpdate",
                         {{"type", "boolean"},
                          {"description",
                           "Whether the room follows the deployment's image when it is next entered: false "
                           "locks it to what it is rolled onto, true lets it follow. Omit to leave the "
                           "room as it was."}}}}}},
  });
  Ndmspc::RegisterMcpTool("ndmspc/room/list", {
      .description = "List the rooms the router is currently tracking (with their last-seen time). A "
                     "room whose creation is still running is listed as well, with state=preparing and "
                     "the phase it has reached; one whose creation failed is listed with state=failed "
                     "and the error.",
      .methods     = {"GET"},
  });
  Ndmspc::RegisterMcpTool("ndmspc/room/capacity", {
      .description = "Report the cluster's capacity for rooms: what its nodes have (allocatable), what "
                     "the rooms and everything else already reserve (requests), and what is left "
                     "(free, plus a per-node breakdown). These are reservations, not live usage - the "
                     "same numbers the scheduler weighs, which is what decides whether another room "
                     "can start. Needs read access to nodes and pods cluster-wide: without it the "
                     "answer carries complete=false and only the parts it could read.",
      .methods     = {"GET"},
  });
  Ndmspc::RegisterMcpTool("ndmspc/room/close", {
      .description = "Delete a room's HTTPRoute and Knative Service immediately.",
      .methods     = {"DELETE"},
      .inputSchema = {{"properties", {{"room", {{"type", "string"}}}}}},
  });
  Ndmspc::RegisterMcpTool("ndmspc/room/clear", {
      .description = "Forget a room's session - the file it opened and the steps under it that would be "
                     "replayed when it wakes - so the room comes back empty. A room that is running is "
                     "told to forget it as well, or its next change would report the same session back. "
                     "The room itself is not touched (use room/close to delete it).",
      .methods     = {"DELETE"},
      .inputSchema = {{"properties", {{"room", {{"type", "string"}}}}}},
  });
  // Internal plumbing: what a socket is pushed is what it watches, so a view says what it is showing.
  // Hidden because it is not a user-facing room action.
  Ndmspc::RegisterMcpTool("ndmspc/room/watch", {
      .description = "Internal: set the topics this socket is pushed (rooms, room/<id>).",
      .methods     = {"POST"},
      .hidden      = true,
      .inputSchema = {{"properties",
                       {{"topics",
                         {{"type", "array"},
                          {"items", {{"type", "string"}}},
                          {"description", "What to watch: rooms, and room/<id> for one room's session."}}}}}},
  });
  // Internal plumbing: a room reports its session here and fetches it back when it wakes.
  // Hidden because it is not a user-facing room action.
  Ndmspc::RegisterMcpTool("ndmspc/room/state", {
      .description = "Internal: store or fetch a room's session snapshot.",
      .methods     = {"GET", "POST"},
      .hidden      = true,
      .inputSchema = {{"properties", {{"room", {{"type", "string"}}}}}},
  });
  Ndmspc::RegisterMcpTool("ndmspc/room/backup", {
      .description = "Export the tracked rooms and their sessions as one JSON document, for backup or "
                     "for restoring onto another deployment. It carries no ROOT data, only the "
                     "session (file, navigator, drill-down), plus the size and image each room was "
                     "created at. Name one room to get a document holding just that room. For one "
                     "room's configuration - what to hand to somebody else - see room/config.",
      .methods     = {"GET"},
      .inputSchema = {{"properties",
                       {{"room",
                         {{"type", "string"},
                          {"description",
                           "Export this one room alone instead of every room the caller may see."}}}}}},
  });
  Ndmspc::RegisterMcpTool("ndmspc/room/config", {
      .description = "Export one room's configuration: the file it opened, the steps that were run, "
                     "the size it was created at, and what was on screen (the sessions, the pads and "
                     "their tabs, the drill-down). It holds nothing about the room itself - no id, no "
                     "owner, no links - so it is what somebody hands to somebody else, and what "
                     "ndmspc/room/import takes.",
      .methods     = {"GET"},
      .inputSchema = {{"properties", {{"room", {{"type", "string"}}}}}},
  });
  Ndmspc::RegisterMcpTool("ndmspc/room/restore", {
      .description = "Ensure every room named in a document from room/backup and replay its session. "
                     "Additive by default: rooms already present are left alone and a live session is "
                     "never overwritten. With replace=true a room the document names that is already "
                     "there is deleted first, so the document's session is what comes back.",
      .methods     = {"POST"},
      .inputSchema = {{"properties",
                       {{"document",
                         {{"type", "object"},
                          {"description", "A document produced by room/backup."}}},
                        {"replace",
                         {{"type", "boolean"},
                          {"description",
                           "Delete a room the document names that is already there before restoring "
                           "it, so the document's session wins over whatever the room holds. "
                           "Defaults to false (a room already in use is left alone)."}}}}}},
  });
  Ndmspc::RegisterMcpTool("ndmspc/room/import", {
      .description = "Replace one room with the configuration room/config answers with (or with one "
                     "room of a document from room/backup). The room is deleted if it is already "
                     "there - its current work is lost - and created again carrying that "
                     "configuration, so what comes back is the configuration and nothing of the old "
                     "room. A room that is not there yet is simply created.",
      .methods     = {"POST"},
      .inputSchema = {{"properties",
                       {{"room",
                         {{"type", "string"}, {"description", "The room to import into."}}},
                        {"config",
                         {{"type", "object"},
                          {"description",
                           "A config from room/config, or a document from room/backup."}}},
                        {"profile",
                         {{"type", "string"},
                          {"description",
                           "The size to create the room at. Defaults to the config's own, then to "
                           "the skeleton's."}}}}}},
  });

  Ndmspc::RegisterMcpTool("ndmspc/stats/summary", {
      .description = "Aggregate room and UI usage: distinct users in the last 24h, 7d and 30d, rooms "
                     "opened/active, average time spent in a room, idle time in a room and in the UI, "
                     "and the client/server/image versions seen. 'range' picks the window whose "
                     "breakdown and series are reported (24h, 7d, 30d or all of what is on disk; the "
                     "day/week/month user counts are always present). 'scope=me' narrows the whole "
                     "answer to the caller's own sessions and the rooms they own; an admin may "
                     "narrow it to one person with 'user'. Anonymous where "
                     "NDMSPC_STATS_PUBLIC is on, and it "
                     "never carries a user name.",
      .methods     = {"GET"},
      .inputSchema = {{"properties",
                       {{"range",
                         {{"type", "string"},
                          {"enum", {"24h", "7d", "30d", "all"}},
                          {"description",
                           "Window for the breakdown and series (default 24h; all = everything on disk)."}}},
                        {"scope",
                         {{"type", "string"},
                          {"enum", {"all", "me"}},
                          {"description",
                           "all (default) is everyone; me is the caller's own usage and rooms."}}},
                        {"user",
                         {{"type", "string"},
                          {"description",
                           "A person to report on instead of everyone (admins only)."}}}}}},
  });
  Ndmspc::RegisterMcpTool("ndmspc/stats/users", {
      .description = "Per-user usage for a window: first/last seen, room sessions and seconds, UI "
                     "sessions, seconds and idle time, the rooms entered and the client versions "
                     "used. An admin (NDMSPC_ROOM_ADMINS) reads everybody, or one person with "
                     "'user'; anyone else may ask for 'scope=me' and is answered with their own row "
                     "only.",
      .methods     = {"GET"},
      .inputSchema = {{"properties",
                       {{"range",
                         {{"type", "string"},
                          {"enum", {"24h", "7d", "30d", "all"}},
                          {"description", "Window to report (default 24h)."}}},
                        {"scope",
                         {{"type", "string"},
                          {"enum", {"all", "me"}},
                          {"description",
                           "all (default, admins only) is everyone; me is the caller's own row."}}},
                        {"user",
                         {{"type", "string"},
                          {"description",
                           "A person to report on instead of everyone (admins only)."}}}}}},
  });
  Ndmspc::RegisterMcpTool("ndmspc/stats/export", {
      .description = "The raw usage records for a window as CSV (type=users or type=rooms). "
                     "Restricted to NDMSPC_ROOM_ADMINS: it is what the router wrote, user names "
                     "included.",
      .methods     = {"GET"},
      .inputSchema = {{"properties",
                       {{"range",
                         {{"type", "string"},
                          {"enum", {"24h", "7d", "30d", "all"}},
                          {"description", "Window to export (default 24h)."}}},
                        {"type",
                         {{"type", "string"},
                          {"enum", {"users", "rooms"}},
                          {"description", "Which event family to export (default users)."}}}}}},
  });
  Ndmspc::RegisterMcpTool("ndmspc/stats/presence", {
      .description = "Internal: a UI tab reports whether it is visible or hidden, so UI sessions and "
                     "idle time can be measured.",
      .methods     = {"POST"},
      .hidden      = true,
      .inputSchema = {{"properties",
                       {{"state",
                         {{"type", "string"},
                          {"enum", {"visible", "hidden", "offline"}},
                          {"description", "What the tab is doing now."}}},
                        {"instance",
                         {{"type", "string"},
                          {"description", "One id per tab (kept for the life of that tab)."}}}}}},
  });

  // -------------------------------------------------------------------------
  //  /api/ndmspc/room/open — ensure a room and hand back its URL
  // -------------------------------------------------------------------------
  handlers["ndmspc/room/open"] = [](std::string method, json & in, json & out, json & /*wsOut*/,
                             std::map<std::string, TObject *> &) {
    NRoomRouter::Instance().HandleOpen(method, in, out);
  };
  // -------------------------------------------------------------------------
  //  /api/ndmspc/room/upgrade — roll one room onto a chosen image tag
  // -------------------------------------------------------------------------
  handlers["ndmspc/room/upgrade"] = [](std::string method, json & in, json & out, json & /*wsOut*/,
                                std::map<std::string, TObject *> &) {
    NRoomRouter::Instance().HandleUpgrade(method, in, out);
  };
  // -------------------------------------------------------------------------
  //  /api/ndmspc/room/status — report a room's state
  // -------------------------------------------------------------------------
  handlers["ndmspc/room/status"] = [](std::string method, json & in, json & out, json & /*wsOut*/,
                             std::map<std::string, TObject *> &) {
    NRoomRouter::Instance().HandleStatus(method, in, out);
  };
  // -------------------------------------------------------------------------
  //  /api/ndmspc/room/list — rooms the router is tracking
  // -------------------------------------------------------------------------
  handlers["ndmspc/room/list"] = [](std::string method, json & in, json & out, json & /*wsOut*/,
                             std::map<std::string, TObject *> &) {
    NRoomRouter::Instance().HandleList(method, in, out);
  };
  // -------------------------------------------------------------------------
  //  /api/ndmspc/room/capacity — what the cluster has, and what the rooms reserve
  // -------------------------------------------------------------------------
  handlers["ndmspc/room/capacity"] = [](std::string method, json & in, json & out, json & /*wsOut*/,
                                 std::map<std::string, TObject *> &) {
    NRoomRouter::Instance().HandleCapacity(method, in, out);
  };
  // -------------------------------------------------------------------------
  //  /api/ndmspc/room/close — delete a room
  // -------------------------------------------------------------------------
  handlers["ndmspc/room/close"] = [](std::string method, json & in, json & out, json & /*wsOut*/,
                             std::map<std::string, TObject *> &) {
    NRoomRouter::Instance().HandleClose(method, in, out);
  };
  // -------------------------------------------------------------------------
  //  /api/ndmspc/room/clear — forget a room's stored session
  // -------------------------------------------------------------------------
  //
  // What a user asks for before entering a room: drop the session the room would replay, so it comes
  // back empty. The room itself - its Service, its size, its owner - is untouched; room/close is what
  // deletes a room.
  handlers["ndmspc/room/clear"] = [](std::string method, json & in, json & out, json & /*wsOut*/,
                             std::map<std::string, TObject *> &) {
    NRoomRouter::Instance().HandleClear(method, in, out);
  };
  // -------------------------------------------------------------------------
  //  /api/ndmspc/room/watch — set what this socket is pushed
  // -------------------------------------------------------------------------
  handlers["ndmspc/room/watch"] = [](std::string method, json & in, json & out, json & /*wsOut*/,
                              std::map<std::string, TObject *> &) {
    NRoomRouter::Instance().HandleWatch(method, in, out);
  };
  // -------------------------------------------------------------------------
  //  /api/ndmspc/room/state — the session snapshot a room reports and fetches back
  // -------------------------------------------------------------------------
  //
  // Not a user-facing action: a room pushes its session here after it changes, and reads it
  // back when it starts, so a room that scaled to zero can come back as it was left.
  //
  // The room id travels in the body, never as a query: a `?room=` query would be matched by
  // the room's own HTTPRoute and routed to the room instead of to the router. A POST that
  // carries a `snapshot` stores it; a POST without one reads the stored snapshot back. The
  // read is a POST because NDMSPC's HTTP client forwards the body for POST but not for GET,
  // so a GET could only ever be used by hand with curl (GET is still accepted for that).
  handlers["ndmspc/room/state"] = [](std::string method, json & in, json & out, json & /*wsOut*/,
                             std::map<std::string, TObject *> &) {
    NRoomRouter::Instance().HandleState(method, in, out);
  };
  // -------------------------------------------------------------------------
  //  /api/ndmspc/room/backup — export the rooms and their sessions as one document
  // -------------------------------------------------------------------------
  //
  // The document holds the room set and each room's session, so it can be restored onto this
  // deployment after losing the rooms, or onto a new one. It is not a Kubernetes manifest dump:
  // rooms are re-created from the current skeleton and their routes re-pinned, because a
  // backed-up HTTPRoute pins a revision name that will not exist after a rebuild. It carries no
  // data - ROOT files are not persisted - so what comes back is the session, not files.
  //
  // Nothing is called on the rooms, so exporting never wakes an idle room.
  handlers["ndmspc/room/backup"] = [](std::string method, json & in, json & out, json & /*wsOut*/,
                             std::map<std::string, TObject *> &) {
    NRoomRouter::Instance().HandleBackup(method, in, out);
  };
  // -------------------------------------------------------------------------
  //  /api/ndmspc/room/config — one room's configuration, and nothing about the room
  // -------------------------------------------------------------------------
  //
  // What somebody hands to somebody else: the file, the steps that were run, the size, and what was on
  // screen. No id, no owner, no links - so there is nothing in it that reaches back into the room it
  // came from, and the person importing it gets a room of their own holding that configuration.
  handlers["ndmspc/room/config"] = [](std::string method, json & in, json & out, json & /*wsOut*/,
                               std::map<std::string, TObject *> &) {
    NRoomRouter::Instance().HandleConfig(method, in, out);
  };
  // -------------------------------------------------------------------------
  //  /api/ndmspc/room/restore — ensure every room in a document and replay its session
  // -------------------------------------------------------------------------
  //
  // Additive and convergent by default: rooms are created (or rolled) from the current skeleton and
  // their sessions replayed, rooms not named in the document are untouched, nothing is deleted, and a
  // room that already has a file open is left alone. `replace` asks for the document's sessions to
  // win instead: a room the document names that is already there is deleted first, so it is created
  // again holding what the document says. Per-room failures are reported rather than aborting the
  // whole restore.
  handlers["ndmspc/room/restore"] = [](std::string method, json & in, json & out, json & /*wsOut*/,
                             std::map<std::string, TObject *> &) {
    NRoomRouter::Instance().HandleRestore(method, in, out);
  };
  // -------------------------------------------------------------------------
  //  /api/ndmspc/room/import — replace one room with one from a config
  // -------------------------------------------------------------------------
  //
  // One room, not a set: the config is a document holding that room (what room/backup answers for a
  // single room). It is all-or-nothing - the room is deleted if it is there and created again carrying
  // the config's session - because a room takes its session as it starts and latches: there is no way
  // to hand a session to a room that is already running, so the session has to be on the room before
  // it exists. Naming a room that is not there simply creates it.
  handlers["ndmspc/room/import"] = [](std::string method, json & in, json & out, json & /*wsOut*/,
                               std::map<std::string, TObject *> &) {
    NRoomRouter::Instance().HandleImport(method, in, out);
  };
  // -------------------------------------------------------------------------
  //  /api/ndmspc/stats/* — what the router recorded about rooms and the people in them
  // -------------------------------------------------------------------------
  handlers["ndmspc/stats/summary"] = [](std::string method, json & in, json & out, json & /*wsOut*/,
                                std::map<std::string, TObject *> &) {
    NRoomRouter::Instance().HandleStatsSummary(method, in, out);
  };
  handlers["ndmspc/stats/users"] = [](std::string method, json & in, json & out, json & /*wsOut*/,
                              std::map<std::string, TObject *> &) {
    NRoomRouter::Instance().HandleStatsUsers(method, in, out);
  };
  handlers["ndmspc/stats/export"] = [](std::string method, json & in, json & out, json & /*wsOut*/,
                               std::map<std::string, TObject *> &) {
    NRoomRouter::Instance().HandleStatsExport(method, in, out);
  };
  handlers["ndmspc/stats/presence"] = [](std::string method, json & in, json & out, json & /*wsOut*/,
                                 std::map<std::string, TObject *> &) {
    NRoomRouter::Instance().HandleStatsPresence(method, in, out);
  };
  return true;
}

// ===========================================================================
//  room/open
// ===========================================================================
void NRoomRouter::HandleOpen(const std::string & method, json & in, json & out)
{
  Adopt();
  Sweep();

  if (!(method.find("GET") != std::string::npos || method.find("POST") != std::string::npos)) {
    out["result"] = "failure";
    out["error"]  = "Unsupported HTTP method for room/open";
    return;
  }

  NoteUi(in);

  const std::string id = RequestId(in);
  if (id.empty()) {
    out["result"] = "failure";
    out["error"]  = "Missing room id (send it in the body as {\"room\": \"<id>\"})";
    return;
  }

  // A room belongs to whoever creates it, and room/open is the call that creates one - so this is
  // where both halves of that rule are applied. The id names the room: one that already exists is
  // that room (and is refused to a caller it does not belong to, since this call answers with the
  // room's own link), while an id that names nothing yet becomes the caller's own - which is what
  // lets two people both have a room called "mine", one named after each of them.
  const NRequestIdentity identity = RequestIdentity(in);
  if (RefuseGuest(identity, out)) return;
  const NRoomRef         ref     = Resolve(id, identity);
  bool                   created = false;
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(ref.name);
    if (it == fRooms.end()) {
      created = true;
      if (!identity.Empty()) {
        NRoomState & state = fRooms[ref.name];
        state.name         = ref.name;
        state.value        = ref.value;
        state.owner        = identity.Owner();
      }
    }
    else if (!MaySee(it->second, identity)) {
      out["result"] = "failure";
      out["code"]   = kNotOwner;
      out["error"]  = NRoomRouter::NotOwnerMessage(ref.value, it->second.owner);
      return;
    }
  }

  // Creating a room is slow and the router serves one request at a time, so the caller decides
  // whether to wait for it (the default, which is what scripts relied on) or to be told that it
  // is being prepared and poll room/status: the work then runs off the request path, which keeps
  // the router answering everyone else and lets several rooms be prepared at once. The session
  // replay - the call that wakes the room - happens inside that work either way.
  // The size the caller asks for, if any: resolved against the skeleton while the room is created,
  // so a name this deployment does not offer comes back as a failure with `unknown_profile`.
  const std::string profile = NRoomRouter::RequestProfile(in);

  const bool wait = NRoomRouter::WaitFlag(fConfig, in);
  json        payload;
  std::string error;
  std::string code;
  Outcome     outcome = Outcome::Failed;
  try {
    outcome = EnsureStart(ref.value, profile, /*image=*/std::string(), wait, Replay::Stored, payload, error, code);
  }
  catch (const std::exception & e) {
    // A failure here must not take the router down with it: report it like any other.
    error   = std::string("cannot create the room: ") + e.what();
    code.clear();
    outcome = Outcome::Failed;
  }
  // A room waiting for cluster resources is not a failure of this call: the room exists, and the
  // answer carries its link and the reason it is not serving yet.
  if (outcome == Outcome::Failed) {
    NLogError("[room] open failed for '%s': %s", ref.value.c_str(), error.c_str());
    out["result"] = "failure";
    out["error"]  = error;
    if (!code.empty()) out["code"] = code;
    // A creation that failed because the room's container keeps dying says so in its own terms: the
    // reason is what tells a user to give the room a bigger profile.
    const json lastError = RoomLastError(ref.name);
    if (!lastError.empty()) out["payload"]["lastError"] = lastError;
    // A watcher sees the failure now: the watch thread is woken to publish it.
    PublishNow();
    return;
  }
  const std::string state = payload.value("state", std::string());
  if (state == "preparing") {
    NLogInfo("[room] room '%s' is being prepared (%s)", ref.value.c_str(), payload.value("phase", "").c_str());
  }
  else if (state == "pending") {
    NLogInfo("[room] room '%s' is waiting for cluster resources: %s", ref.value.c_str(), error.c_str());
  }
  else {
    NLogInfo("[room] room '%s' %s (%s)", ref.value.c_str(), created ? "created" : "already there",
             payload.value("revision", "").c_str());
  }

  // Whether this call made the room or found it: the answer is the same either way - room/open is
  // ensure, which is what every client relies on - but a client that just pressed "create" may want
  // to say which of the two happened.
  payload["created"] = created;

  // Opening a room that already exists is often the first half of entering an idle one: a client asks
  // for the link before it opens the room. Say now whether there is anywhere to wake it to, so a view
  // can warn before a socket waits on a pod that will never start (a scaled-to-zero room goes through
  // WaitReady's `created == ready` shortcut without ever reading a pod).
  if (!created && payload.value("state", std::string()) == "ready") {
    const json pods     = RoomPods(ref.name, payload.value("revision", std::string()));
    bool       inUse    = false;
    bool       starting = false;
    for (const auto & pod : pods.value("items", json::array())) {
      if (pod.value("status", json::object()).value("phase", "") == "Running") {
        inUse = true;
        break;
      }
      // Placed by the scheduler but not running yet: the start is already on its way.
      const std::string node = pod.value("spec", json::object()).value("nodeName", std::string());
      if (!node.empty() && !pod.value("metadata", json::object()).contains("deletionTimestamp")) {
        starting = true;
      }
    }
    if (!inUse) {
      NRoomState room;
      {
        std::lock_guard<std::mutex> lock(fMutex);
        const auto                  it = fRooms.find(ref.name);
        if (it != fRooms.end()) room = it->second;
      }
      std::string unschedulable;
      PodUnschedulable(pods, unschedulable);
      const json capacity =
          room.profile.empty() ? json::object() : ProbeCapacity(room.profile);
      const json probe = WakeProbe(room, unschedulable, capacity, starting);
      if (!probe.empty()) {
        const bool wakeable = probe.value("wakeable", false);
        payload["wakeable"]      = wakeable;
        payload["wakeWaiting"]   = probe.value("wakeWaiting", false);
        payload["wakeCheckedAt"] = probe.value("checkedAt", 0L);
        if (!wakeable) {
          payload["wakeError"] = probe.value("error", "");
          // Only a wake actually in flight is a room state: the capacity prediction is an advisory
          // (`wakeable`/`wakeError`), so an idle room keeps reading idle until somebody starts it.
          if (probe.value("waiting", false)) {
            payload["state"] = "pending";
            payload["error"] = probe.value("error", "");
            payload["code"]  = probe.value("code", std::string(kNoCapacity));
          }
        }
      }
    }
  }

  // What happened to the room last time, when anything did: a client that is opening a room back up
  // is exactly the client that wants to know its predecessor ran out of memory.
  const json lastError = RoomLastError(ref.name);
  if (!lastError.empty()) payload["lastError"] = lastError;

  // A watcher sees the room the moment it is opened: the watch thread is woken to publish it.
  PublishNow();

  // Usage: one row per successful open, whichever way the room was created (the room/open call is
  // also the entry point of the UI's create button).
  const std::string usageOwner   = payload.value("owner", identity.Owner());
  const std::string usageProfile = payload.value("profile", profile);
  const std::string usageImage   = payload.value("image", std::string());
  const std::string usageTag     = payload.value("imageTag", usageImage.empty() ? "" : NdmspcImageTag(usageImage));
  fStats.RoomEvent("open", ref.value, usageOwner, usageProfile, usageImage, usageTag, NdmspcServerVersion(),
                   std::string(created ? "created" : "reopened") + ";state=" + state);

  out["result"]  = "success";
  out["payload"] = payload;
}

// ===========================================================================
//  room/upgrade
// ===========================================================================
//
// Whether a room/upgrade should roll a room even while somebody is in it: body "force", or the
// query's. Off by default - rolling replaces the room's revision, so an open websocket would be
// dropped under whoever is in the room.
static bool NdmspcRoomForce(const json & in)
{
  if (in.is_object()) {
    if (in.contains("force")) {
      if (in["force"].is_boolean()) return in["force"].get<bool>();
      if (in["force"].is_number_integer()) return in["force"].get<int>() != 0;
      if (in["force"].is_string()) return NRoomConfig::ParseBool(in["force"].get<std::string>(), false);
    }
    if (in.contains("_query") && in["_query"].is_string()) {
      const auto params = NRoomRouter::ParseQuery(in["_query"].get<std::string>());
      const auto it     = params.find("force");
      if (it != params.end()) return NRoomConfig::ParseBool(it->second, false);
    }
  }
  return false;
}

// Rolls one room onto a chosen image tag (see "Room image" in the header note). The tag is one the
// deployment offers - the skeleton's `imageTags`, or the skeleton's own current tag - so a room can be
// upgraded to a newer release or reverted to an older one, one room at a time.
void NRoomRouter::HandleUpgrade(const std::string & method, json & in, json & out)
{
  if (method.find("POST") == std::string::npos) {
    out["result"] = "failure";
    out["error"]  = "Unsupported HTTP method for room/upgrade";
    return;
  }

  NoteUi(in);

  const std::string id = RequestId(in);
  if (id.empty()) {
    out["result"] = "failure";
    out["error"]  = "Missing room id (send it in the body as {\"room\": \"<id>\"})";
    return;
  }

  Adopt();

  const NRequestIdentity identity = RequestIdentity(in);
  if (RefuseGuest(identity, out)) return;
  const NRoomRef         ref      = Resolve(id, identity);
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(ref.name);
    if (it != fRooms.end() && !MaySee(it->second, identity)) {
      out["result"] = "failure";
      out["code"]   = kNotOwner;
      out["error"]  = NRoomRouter::NotOwnerMessage(ref.value, it->second.owner);
      return;
    }
  }

  json        skeleton;
  std::string skeletonError;
  if (!Skeleton(skeleton, skeletonError)) {
    out["result"] = "failure";
    out["error"]  = skeletonError;
    return;
  }

  // Strict on a guest link. The role **is** the token's level (RW = owner, RO = guest), so a caller that
  // presents the room's read-only token may not roll it, whatever identity is behind that request - that
  // difference cannot be left to the page to respect. A request with no `token` at all is a caller talking
  // to the router as themselves (the rooms list, a script), which the ownership check above has decided;
  // one that names a token the room does not have is refused for the same reason a guest is.
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(ref.name);
    if (it != fRooms.end()) {
      const std::string presented = in.value("token", std::string());
      const bool        guest     = !presented.empty() && presented != it->second.tokenRw;
      if (guest) {
        out["result"] = "failure";
        out["code"]   = "read_only";
        out["error"]  = "That link may only read this room, so it cannot roll it onto another image.";
        return;
      }
    }
  }

  // Whether this room should follow the deployment from here on: asked for in the same request as the roll,
  // because that is where the question belongs - the dialog's "keep this room on this revision" checkbox
  // travels with the version it is rolling to. Absent leaves the room as it was, so a caller that only
  // wanted to roll it does not thereby change what it does the next time it is entered.
  if (in.contains("autoUpdate") && in["autoUpdate"].is_boolean()) {
    SetAutoUpdate(ref.name, in["autoUpdate"].get<bool>());
  }

  // The version to roll onto, named one of two ways (see "Room image"):
  //  - `image`: a full reference, allowed only when it is one this room has actually run (a revision in
  //    its history) or the skeleton's own image. That is what a rollback picks from, and it is the only
  //    way to reach a version whose repository is not the skeleton's.
  //  - `tag`: composed onto the skeleton image's repository, and one the deployment offers (room/list's
  //    imageTags, or the current tag). Without either, the current tag is the plain "update this room".
  const std::string name      = ref.name;
  const std::string requested = NRoomRouter::RequestImage(in);
  std::string       image;
  if (!requested.empty()) {
    bool known = (requested == NdmspcRoomImage(skeleton));
    if (!known) {
      for (const auto & version : RoomVersions(name, std::string())) {
        if (version.value("image", std::string()) == requested) {
          known = true;
          break;
        }
      }
    }
    if (!known) {
      out["result"] = "failure";
      out["code"]   = kUnknownImage;
      out["error"]  = "Unknown image '" + requested +
                      "' (roll back to one of the images room/status reports as versions, or pass a tag)";
      return;
    }
    image = requested;
  }
  else {
    std::string tag      = RequestImageTag(in);
    const json  offered  = ImageTags(skeleton);
    auto        offers   = [&offered](const std::string & value) {
      for (const auto & entry : offered) {
        if (entry.is_string() && entry.get<std::string>() == value) return true;
      }
      return false;
    };
    if (tag.empty()) tag = NdmspcImageTag(NdmspcRoomImage(skeleton));
    if (tag.empty() || tag == "latest" || !offers(tag)) {
      out["result"] = "failure";
      out["code"]   = kUnknownImage;
      out["error"]  = "Unknown image tag '" + tag +
                      "' (this deployment offers the tags room/list reports as imageTags)";
      return;
    }
    image = NRoomRouter::WithTag(NdmspcRoomImage(skeleton), tag);
  }

  // Rolling replaces the room's revision, so a room somebody is in is refused unless the caller says
  // to go ahead: an open websocket would otherwise be dropped under whoever is in the room.
  if (!NdmspcRoomForce(in)) {
    NRoomState room;
    bool       tracked = false;
    {
      std::lock_guard<std::mutex> lock(fMutex);
      const auto                  it = fRooms.find(name);
      if (it != fRooms.end() && !it->second.preparing) {
        tracked = true;
        room    = it->second;
      }
    }
    if (tracked && RoomInUse(room)) {
      out["result"] = "failure";
      out["code"]   = kInUse;
      out["error"]  = "room '" + ref.value + "' is in use; pass force=true to replace its revision";
      return;
    }
  }

  const bool wait = NRoomRouter::WaitFlag(fConfig, in);

  std::string previousTag;
  std::string roomOwner;
  std::string roomProfile;
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(name);
    if (it != fRooms.end()) {
      previousTag = it->second.image.empty() ? "" : NdmspcImageTag(it->second.image);
      roomOwner   = it->second.owner;
      roomProfile = it->second.profile;
    }
  }

  json        payload;
  std::string error;
  std::string code;
  Outcome     outcome = Outcome::Failed;
  try {
    outcome = EnsureStart(ref.value, /*profile=*/std::string(), image, wait, Replay::Stored, payload, error, code);
  }
  catch (const std::exception & e) {
    error   = std::string("cannot upgrade the room: ") + e.what();
    code.clear();
    outcome = Outcome::Failed;
  }
  if (outcome == Outcome::Failed) {
    NLogError("[room] upgrade failed for '%s': %s", ref.value.c_str(), error.c_str());
    out["result"] = "failure";
    out["error"]  = error;
    if (!code.empty()) out["code"] = code;
    PublishNow();
    return;
  }

  payload["room"] = ref.value;
  payload["name"] = name;
  NLogInfo("[room] room '%s' is being rolled onto %s", ref.value.c_str(), image.c_str());

  const std::string newTag = payload.value("imageTag", NdmspcImageTag(image));
  fStats.RoomEvent("upgrade", ref.value, roomOwner.empty() ? identity.Owner() : roomOwner, roomProfile, image,
                   newTag, NdmspcServerVersion(), "from=" + previousTag + ";to=" + newTag);

  PublishNow();
  out["result"]  = "success";
  out["payload"] = payload;
}

// ===========================================================================
//  room/status
// ===========================================================================
void NRoomRouter::HandleStatus(const std::string & method, json & in, json & out)
{
  NoteUi(in);
  if (method.find("GET") == std::string::npos) {
    out["result"] = "failure";
    out["error"]  = "Unsupported HTTP method for room/status";
    return;
  }

  const std::string id = RequestId(in);
  if (id.empty()) {
    out["result"] = "failure";
    out["error"]  = "Missing room id";
    return;
  }

  // Which room this id names, and whose it is, are both read from the registry - so a router that has
  // just started has to read the cluster back first, or it reports someone's room as untracked.
  Adopt();

  const NRequestIdentity identity = RequestIdentity(in);
  const NRoomRef         ref      = Resolve(id, identity);

  // Deliberately not touched: reading a room's state is what a view does when it selects a row, and
  // that is nobody being in the room. Counting it as a use kept a room alive for as long as somebody
  // had it selected - its expiry jumped back to the TTL every time the list was refreshed - which is
  // the opposite of what the TTL is for. `room/open` is the call that says somebody wants a room, and
  // that is where the clock moves; a room in use is spared by its pod (see HandleList).

  // Somebody else's room is not this caller's to look at: its answer carries the room's links and
  // the session it is in.
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(ref.name);
    if (it != fRooms.end() && !MaySee(it->second, identity)) {
      out["result"] = "failure";
      out["code"]   = kNotOwner;
      out["error"]  = NRoomRouter::NotOwnerMessage(ref.value, it->second.owner);
      return;
    }
  }

  // The idle TTL is enforced here too, not only on a create: a view polls room/status (and room/list),
  // and an expired room should go while it is being watched. This runs after the Touch above, so the
  // room the caller asked about is never the one that goes.
  Sweep();

  // A room that was waiting for cluster resources and can be placed now is finished here, before the
  // registry is read, so this answer reports what the room has become rather than what it waited for.
  ConvergePending(ref.name, ref.value);

  // Why its container last died, while the cluster still remembers: a room that is not serving has
  // no other witness, and this is the call a client makes when it wants to know what happened.
  const json itsPods = RoomPods(ref.name, "").value("items", json::array());
  for (const auto & pod : itsPods) {
    const json termination = NRoomRouter::PodTermination(pod);
    if (termination.empty()) continue;
    NoteTermination(ref.name, termination);
    break;
  }

  out["result"]       = "success";
  out["payload"]["room"]       = ref.value;
  out["payload"]["name"]       = ref.name;
  out["payload"]["param"]      = fConfig.param;
  out["payload"]["pendingTtl"] = fConfig.pendingTtlSec;

  // What its creation is doing, if anything: a room is registered as soon as its creation
  // starts, so a client can say what it is waiting for rather than only that it is not ready.
  std::string state;
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(ref.name);
    out["payload"]["tracked"]      = (it != fRooms.end());
    if (it != fRooms.end()) {
      out["payload"]["revision"]    = it->second.revision;
      out["payload"]["lastSeen"]    = it->second.lastSeen;
      out["payload"]["hasSnapshot"] = !it->second.snapshot.empty();
      // The links that open this room: a client needs them to hand one out, and until the room is
      // adopted they are the only record of the tokens.
      const json access = NRoomRouter::AccessJson(it->second.tokenRw, it->second.tokenRo);
      if (!access.empty()) out["payload"]["access"] = access;
      if (!it->second.owner.empty()) out["payload"]["owner"] = it->second.owner;
      if (!it->second.profile.empty()) out["payload"]["profile"] = it->second.profile;
      const json lastError = NRoomRouter::LastErrorJson(it->second.lastReason, it->second.lastExit,
                                                        it->second.lastAt, it->second.lastRestarts);
      if (!lastError.empty()) out["payload"]["lastError"] = lastError;
      // How the last creation left the room's session: a client that waited for a create with
      // wait=false follows it through here, and what the replay did belongs in that answer.
      if (!it->second.session.empty()) out["payload"]["session"] = it->second.session;
      if (it->second.startedAt > 0) out["payload"]["startedAt"] = it->second.startedAt;
      if (it->second.phase == "ready" && it->second.startedAt > 0 && it->second.finishedAt > 0 &&
          it->second.finishedAt >= it->second.startedAt) {
        out["payload"]["startedIn"] = it->second.finishedAt - it->second.startedAt;
      }
      if (it->second.preparing) {
        out["payload"]["preparing"] = true;
        out["payload"]["phase"]     = it->second.phase;
        state                       = "preparing";
      }
      else if (it->second.phase == "failed" && !it->second.error.empty()) {
        out["payload"]["phase"] = it->second.phase;
        out["payload"]["error"] = it->second.error;
        if (!it->second.code.empty()) out["payload"]["code"] = it->second.code;
        state = "failed";
      }
      else if (it->second.phase == "pending") {
        // Waiting for cluster resources: the room exists (its Service is what the cluster has to
        // place a pod for) and is not a failure - the reason is reported beside the state.
        out["payload"]["phase"] = it->second.phase;
        if (!it->second.error.empty()) out["payload"]["error"] = it->second.error;
        if (!it->second.code.empty()) out["payload"]["code"] = it->second.code;
        if (it->second.error.empty()) {
          // Adopted after a restart: the Service carries no reason, but the pod still has the
          // scheduler's verdict on it. Keep it in the registry too: the pushes are registry-only, and
          // a reason that exists only in a full poll's answer would appear and disappear between
          // polls - the view's error line would blink.
          std::string verdict;
          if (PodUnschedulable(json{{"items", itsPods}}, verdict)) {
            const std::string reason = NRoomRouter::UnschedulableError(verdict);
            out["payload"]["error"] = reason;
            out["payload"]["code"]  = kNoCapacity;
            it->second.error        = reason;
            it->second.code         = kNoCapacity;
          }
        }
        // How long it has been waiting, so a client can show the age against pendingTtl. Epoch
        // seconds on the wire, which is what a view subtracts from the clock it holds.
        if (it->second.pendingAt > 0) out["payload"]["pendingSince"] = it->second.pendingAt / 1000;
        state = "pending";
      }
    }
  }

  // Report the live cluster view too - for a room that is still being prepared, it is simply
  // not there yet.
  const auto response = Request("GET", SvcPath(ref.name));
  out["payload"]["exists"] = (response.status == 200);
  if (response.status == 200) {
    try {
      const json svc    = json::parse(response.body);
      const json status = svc.value("status", json::object());
      bool       ready  = false;
      const json conditions = status.value("conditions", json::array());
      for (const auto & condition : conditions) {
        if (condition.value("type", "") == "Ready") ready = (condition.value("status", "") == "True");
      }
      out["payload"]["ready"]    = ready;
      out["payload"]["revision"] = status.value("latestReadyRevisionName", "");
      // The image the room runs, and its tag on its own: the room's status is where a client shows
      // what a room is actually on, and the tag is what the list shows beside its name.
      const std::string image = NdmspcFirstImage(svc.value("spec", json::object()));
      if (!image.empty()) {
        out["payload"]["image"]    = image;
        out["payload"]["imageTag"] = NdmspcImageTag(image);
      }
      if (state.empty()) state   = ready ? "ready" : "not ready";

      // What the room may use (see `ServiceResources`): the detail pane asks for it here, and the
      // list reports the same numbers for every room.
      const json resources = NRoomRouter::ServiceResources(svc);
      if (!resources.empty()) out["payload"]["resources"] = resources;
    }
    catch (const std::exception &) {
    }
    // The images this room has run, newest first (see "Room image"): the room's own revision history,
    // which is what a rollback picks from. Only when the Service exists - a room that was never created,
    // or is gone, has no revisions.
    out["payload"]["versions"] = RoomVersions(ref.name, out["payload"].value("revision", std::string()));

    // An idle room's next request is what wakes it, and this is the only place that can say whether
    // there is anywhere to wake it to: a room that is Ready with no pod is asleep, not broken - unless
    // the cluster has no room for its profile, or a wake already left a pod the scheduler refuses.
    // `phase` is only set above for a room the registry calls preparing, failed or pending. The Service
    // itself may be not-Ready precisely because a refused wake flipped it, so `ready` is not required:
    // that is the case this has to explain, and the pod below carries the verdict.
    if (!out["payload"].contains("phase")) {
      bool inUse    = false;
      bool starting = false;
      for (const auto & pod : itsPods) {
        if (pod.value("status", json::object()).value("phase", "") == "Running") {
          inUse = true;
          break;
        }
        // Placed by the scheduler but not running yet: the start is already on its way.
        const std::string node = pod.value("spec", json::object()).value("nodeName", std::string());
        if (!node.empty() && !pod.value("metadata", json::object()).contains("deletionTimestamp")) {
          starting = true;
        }
      }
      if (!inUse) {
        NRoomState room;
        {
          std::lock_guard<std::mutex> lock(fMutex);
          const auto                  it = fRooms.find(ref.name);
          if (it != fRooms.end()) room = it->second;
        }
        // The capacity arithmetic is only affordable (and only meaningful) for a room with a size.
        std::string unschedulable;
        PodUnschedulable(json{{"items", itsPods}}, unschedulable);
        const json capacity =
            room.profile.empty() ? json::object() : ProbeCapacity(room.profile);
        const json probe = WakeProbe(room, unschedulable, capacity, starting);
        if (!probe.empty()) {
          const bool wakeable = probe.value("wakeable", false);
          out["payload"]["wakeable"]      = wakeable;
          out["payload"]["wakeWaiting"]   = probe.value("wakeWaiting", false);
          out["payload"]["wakeCheckedAt"] = probe.value("checkedAt", 0L);
          if (!wakeable) {
            out["payload"]["wakeError"] = probe.value("error", "");
            // A pod the scheduler refuses means a wake is already in flight: that is the room's state.
            // The capacity prediction alone is an advisory, not a state: an idle room stays idle.
            if (probe.value("waiting", false)) {
              state = "pending";
              out["payload"]["error"] = probe.value("error", "");
              out["payload"]["code"]  = probe.value("code", std::string(kNoCapacity));
            }
          }
        }
      }
    }
  }
  if (!state.empty()) out["payload"]["state"] = state;
}

// ===========================================================================
//  room/list
// ===========================================================================
void NRoomRouter::HandleList(const std::string & method, json & in, json & out)
{
  // A list is read by every poll and built for every push tick, so its cost is what decides how
  // fresh a view is. Named when it is slow: the per-room cluster reads are the part that can grow.
  const auto listStarted = std::chrono::steady_clock::now();
  NoteUi(in);
  if (method.find("GET") == std::string::npos) {
    out["result"] = "failure";
    out["error"]  = "Unsupported HTTP method for room/list";
    return;
  }

  // A push (`_brief`) reports the registry's own view and does no cluster reads: it is what tells a
  // view a room just came ready, and a read per room here held that behind the very create it was
  // reporting. A poll (a client asking) still gets the live view - replicas, resources, image.
  const json briefFlag = NdmspcRoomMember(in, "_brief");
  const bool brief     = briefFlag.is_boolean() && briefFlag.get<bool>();

  // The registry is process-local, so a router that has just started holds nothing while the cluster
  // still has the rooms. Adopt before answering: otherwise the list comes back empty - a client sees
  // no rooms at all - until something opens one, which is exactly when adoption used to happen.
  Adopt();

  // The list is what a view polls, so the idle TTL is enforced here as well as on a create: a room
  // nothing has wanted for the TTL (and whose pod has gone) is gone from this answer, rather than from
  // the next one that happens to open a room. A room somebody is in is not idle - see Sweep, and the
  // touch below for a room this read finds running.
  Sweep();

  // Who is asking decides what the list holds: see "Ownership and visibility".
  const NRequestIdentity identity = RequestIdentity(in);

  // What a socket is pushed is what it asked to watch (`ndmspc/room/watch`), not what it reads here:
  // reading the list must not subscribe a connection that never said what it is showing.

  // Why the rooms' containers last died: one pods list for the whole namespace, matched to rooms by
  // the Knative label that carries their Service name. This happens before the registry is read, so
  // a note it finds is part of what this answer reports, and it is one API call however many rooms
  // there are. The pod is deleted when a room scales to zero, which is why what it reports here is
  // remembered rather than looked up again later.
  //
  // The same pass keeps the scheduler's verdict per room: it is what the wake probe below reports for
  // a room an attempted wake left Pending, and collecting it here costs no extra call.
  std::map<std::string, std::string> unschedulableByRoom;
  // A room with a pod the scheduler has placed but that is not running yet: the capacity arithmetic
  // counts it, so it must not be read as a reason the room cannot start.
  std::map<std::string, bool> startingByRoom;
  // What the room pods on their way out still hold, by Service. The capacity snapshot counts them;
  // a list that sees them leave must drop the snapshot, or the rooms they were blocking stay "no
  // capacity" for the rest of the cache's TTL (the state a view came back to after Back).
  json servingTerminating = json::object();
  if (!brief) {
    const auto pods = Request("GET", PodsPath("serving.knative.dev%2Fservice"));
    if (pods.status == 200) {
      std::map<std::string, json> newest;
      try {
        const json allPods = json::parse(pods.body).value("items", json::array());
        for (const auto & pod : allPods) {
          const json        meta    = pod.value("metadata", json::object());
          const std::string service = meta.value("labels", json::object())
                                          .value("serving.knative.dev/service", std::string());
          if (service.empty()) continue;
          const std::string phase = pod.value("status", json::object()).value("phase", std::string());
          const std::string node  = pod.value("spec", json::object()).value("nodeName", std::string());
          const bool        terminating = meta.contains("deletionTimestamp");
          if (terminating && !node.empty() && phase != "Succeeded" && phase != "Failed" &&
              service.rfind(fConfig.prefix, 0) == 0) {
            long cpu = 0;
            long mem = 0;
            for (const auto & container :
                 pod.value("spec", json::object()).value("containers", json::array())) {
              const json requests =
                  container.value("resources", json::object()).value("requests", json::object());
              cpu += CpuMillis(requests.value("cpu", std::string()));
              mem += Bytes(requests.value("memory", std::string()));
            }
            const json held = servingTerminating.value(service, json::object());
            servingTerminating[service] = json{{"cpuMillis", held.value("cpuMillis", 0L) + cpu},
                                               {"memBytes", held.value("memBytes", 0L) + mem}};
          }
          if (phase != "Running" && !node.empty() && !terminating) {
            startingByRoom[service] = true;
          }
          std::string unschedulable;
          if (NRoomRouter::PodUnschedulable(json{{"items", json::array({pod})}}, unschedulable)) {
            unschedulableByRoom[service] = unschedulable;
          }
          const json termination = NRoomRouter::PodTermination(pod);
          if (termination.empty()) continue;
          // A roll leaves two pods around: the later death is the one worth keeping.
          const auto seen = newest.find(service);
          if (seen == newest.end() || termination.value("at", 0L) > seen->second.value("at", 0L)) {
            newest[service] = termination;
          }
        }
      }
      catch (const std::exception &) {
      }
      for (const auto & entry : newest) NoteTermination(entry.first, entry.second);
    }
  }

  json                     rooms = json::array();
  std::vector<std::string> stale;
  {
    std::lock_guard<std::mutex> lock(fMutex);
    for (const auto & entry : fRooms) {
      // Filtered here, before the live status below: a room the caller may not see is also a room
      // whose pod must not be probed (which would wake it) or whose session must not be captured.
      if (!MaySee(entry.second, identity)) continue;
      json room;
      room["name"]     = entry.second.name;
      room["room"]     = entry.second.value;
      room["revision"] = entry.second.revision;
      room["lastSeen"] = entry.second.lastSeen;
      // The image is the registry's own (set at creation/roll), so even a brief push can name it.
      if (!entry.second.image.empty()) {
        room["image"]    = entry.second.image;
        room["imageTag"] = NdmspcImageTag(entry.second.image);
      }
      // When its creation began, and - once it is up - how long that took. Both are the router's own
      // clock (a restart forgets a room's start), so a view shows what the router measured, which is
      // what tells a slow start apart from a slow list.
      if (entry.second.startedAt > 0) room["startedAt"] = entry.second.startedAt;
      if (entry.second.phase == "ready" && entry.second.startedAt > 0 && entry.second.finishedAt > 0 &&
          entry.second.finishedAt >= entry.second.startedAt) {
        room["startedIn"] = entry.second.finishedAt - entry.second.startedAt;
      }
      const json access = NRoomRouter::AccessJson(entry.second.tokenRw, entry.second.tokenRo);
      if (!access.empty()) room["access"] = access;
      if (!entry.second.owner.empty()) room["owner"] = entry.second.owner;
      if (!entry.second.profile.empty()) room["profile"] = entry.second.profile;
      // Whether the room follows the deployment's image on entry: what the UI reads to decide whether it
      // may roll an idle room at all (a locked room is never rolled, whoever moves).
      room["autoUpdate"] = entry.second.autoUpdate;
      // Why its container last died, if it ever did: the reason a room the user expected to be
      // serving is not, which Kubernetes otherwise keeps to itself.
      const json lastError = NRoomRouter::LastErrorJson(entry.second.lastReason, entry.second.lastExit,
                                                        entry.second.lastAt, entry.second.lastRestarts);
      if (!lastError.empty()) room["lastError"] = lastError;
      // A room is listed from the moment its creation starts, carrying what it is waiting for,
      // so a client can show the wait instead of an absent room.
      if (entry.second.preparing) {
        room["preparing"] = true;
        room["phase"]     = entry.second.phase;
        room["state"]     = "preparing";
      }
      else if (entry.second.phase == "failed" && !entry.second.error.empty()) {
        room["phase"] = entry.second.phase;
        room["error"] = entry.second.error;
        if (!entry.second.code.empty()) room["code"] = entry.second.code;
        room["state"] = "failed";
      }
      else if (entry.second.phase == "pending") {
        // Waiting for cluster resources: the room is there, its pod is not - which is a state to
        // show, not a failure. The reason the scheduler gave travels beside it.
        room["phase"] = entry.second.phase;
        if (!entry.second.error.empty()) room["error"] = entry.second.error;
        if (!entry.second.code.empty()) room["code"] = entry.second.code;
        // How long it has been waiting, so a view can show the age against pendingTtl (epoch seconds,
        // as stored in milliseconds for the TTL comparison).
        if (entry.second.pendingAt > 0) room["pendingSince"] = entry.second.pendingAt / 1000;
        room["state"] = "pending";
      }
      else if (brief && entry.second.phase == "ready") {
        // The registry's own word, without asking the cluster: this is the tick that ends a
        // `preparing` row.
        room["phase"] = entry.second.phase;
        room["state"] = "ready";
        room["ready"] = true;
      }
      if (brief) {
        // Keep what the last full read found (replicas, resources, image, ...) so a push does not
        // blank a column between polls; the registry's own fields above win where both speak.
        const auto live = fRoomLive.find(entry.first);
        if (live != fRoomLive.end()) {
          for (auto it = live->second.begin(); it != live->second.end(); ++it) {
            // The failure reason describes the snapshot the last full read saw. A push reports the
            // registry's state, and a room it now calls ready must not carry the reason of a wait that
            // is over - a view would show a failure that no longer exists. `wakeError` is the idle
            // advisory, not a failure: it is why an idle room cannot start, and dropping it between
            // polls made the inspector's idle message lose its text on every push - it blinked.
            const std::string key = it.key();
            if (key == "code" || key == "error" || key == "pendingSince") continue;
            if (!room.contains(key)) room[key] = it.value();
          }
        }
      }
      rooms.push_back(room);
    }
  }

  // Report live state, and drop rooms whose Service has gone away (deleted out
  // of band). A room keeps its Service when idle but scales to zero pods
  // (min-scale 0), so "replicas: 0 / active: false" is the normal resting state
  // - worth showing explicitly rather than leaving the caller guessing.
  for (auto & room : rooms) {
    const std::string name = room.value("name", "");

    // A push says what the registry holds and nothing more (see `_brief` above).
    if (brief) continue;

    // A room that is being prepared has no live view yet: its Service is only being created, so
    // asking for it would report a 404 for one that is not there yet. Its state is what was
    // reported above.
    const std::string state = room.value("state", std::string());
    if (state == "preparing") continue;

    const auto response = Request("GET", SvcPath(name));
    if (response.status == 404) {
      // Nothing is there. For a room being prepared that is the state itself; for a room whose
      // creation failed, it means the failure was cleaned up (see CleanupFailed) - the room no
      // longer exists, so it is dropped here rather than reported as failed for ever, which is what
      // made a room that had already been deleted and re-created elsewhere keep reading as failed.
      stale.push_back(name);
      continue;
    }
    // A failed room that still has its Service is one the router deliberately left alone (a name
    // that is not its own, see kNameConflict): it stays reported as failed, with the reason, and is
    // not given a live view.
    if (state == "failed") continue;
    if (response.status != 200) continue;
    try {
      const json svc    = json::parse(response.body);
      const json status = svc.value("status", json::object());
      bool       ready  = false;
      const json conditions = status.value("conditions", json::array());
      for (const auto & condition : conditions) {
        if (condition.value("type", "") == "Ready") ready = (condition.value("status", "") == "True");
      }
      room["ready"] = ready;
      // The Service is the authority on what the room serves now. A revision created outside this
      // router (a deployment roll) must replace the registry's, or the brief pushes and the room's
      // wake address keep naming the old revision: entering the room then wakes the previous pod
      // while the latest ready one is already running.
      const std::string latestReady = status.value("latestReadyRevisionName", "");
      if (!latestReady.empty()) {
        room["revision"] = latestReady;
        std::lock_guard<std::mutex> lock(fMutex);
        const auto                  it = fRooms.find(name);
        if (it != fRooms.end()) it->second.revision = latestReady;
      }
      if (room.value("state", std::string()) == "pending") {
        // Waiting for resources: the Service is there but not serving. Finish the room if the
        // cluster has placed its pod since the last look; leave it reported as pending while it
        // has not - the scheduler's message is what explains the wait.
        if (ready && ConvergePending(name, room.value("room", ""))) {
          // The snapshot was taken while it was pending: drop what only described the wait.
          room["state"] = "ready";
          room.erase("code");
          room.erase("error");
        }
        else {
          // A restart adopts a pending room without its reason (the Service does not carry one). The
          // pods list above says it again: the scheduler is still refusing the pod.
          const auto verdict = unschedulableByRoom.find(name);
          if (verdict != unschedulableByRoom.end()) {
            const std::string reason = NRoomRouter::UnschedulableError(verdict->second);
            room["code"]             = std::string(kNoCapacity);
            room["error"]            = reason;
            // Keep the reason on the registry as well: a brief push reports the registry and does no
            // cluster reads, so a reason that lived only in this answer would vanish on the next push
            // and come back on the next poll. The view's error line would blink at the poll cadence.
            std::lock_guard<std::mutex> lock(fMutex);
            const auto                  pending = fRooms.find(name);
            if (pending != fRooms.end() && pending->second.phase == "pending") {
              pending->second.code  = kNoCapacity;
              pending->second.error = reason;
            }
          }
        }
      }
      else {
        room["state"] = ready ? "ready" : "not ready";
      }

      // What the room may use, from the Service the router itself stamped: known while the room is
      // scaled to zero, and absent for a room whose skeleton declares nothing.
      const json resources = NRoomRouter::ServiceResources(svc);
      if (!resources.empty()) room["resources"] = resources;

      // The image the room runs, and its tag on its own, so a view can show which tag a room is on (and
      // that an idle room left behind by an upgrade is still on the old one). Both come from here
      // rather than each client parsing the reference: the tag is what the list shows, the whole
      // reference what the detail pane shows.
      const std::string image = NdmspcFirstImage(svc.value("spec", json::object()));
      if (!image.empty()) {
        room["image"]    = image;
        room["imageTag"] = NdmspcImageTag(image);
        // Same for the image: a room rolled by the deployment is on that image, and a registry left
        // on the old one makes the row claim the room is behind and sends the entry through the
        // update path to the revision it already left.
        std::lock_guard<std::mutex> lock(fMutex);
        const auto                  it = fRooms.find(name);
        if (it != fRooms.end()) it->second.image = image;
      }

      const std::string revision = room.value("revision", "");
      if (!revision.empty()) {
        const auto rev = Request("GET", RevisionPath(revision));
        if (rev.status == 200) {
          const int replicas = json::parse(rev.body)
                                   .value("status", json::object())
                                   .value("actualReplicas", 0);
          room["replicas"] = replicas;
          room["active"]   = replicas > 0;
          if (replicas > 0) {
            // When it became active, for a view that says how long it has been in use. The pod is the
            // authority (a router restart does not lose it), and listing pods asks nothing of the room,
            // so this is not itself a use. The earliest still-running pod is the answer: a roll can
            // leave two around for a moment, and the room has been in use since the first of them.
            const json pods  = RoomPods(name, revision);
            const json items = pods.value("items", json::array());
            long       activeSince = 0;
            for (const auto & pod : items) {
              const json status = pod.value("status", json::object());
              if (status.value("phase", "") != "Running") continue;
              const long at = NRoomRouter::Rfc3339(status.value("startTime", std::string()));
              if (at > 0 && (activeSince == 0 || at < activeSince)) activeSince = at;
            }
            if (activeSince > 0) room["activeSince"] = activeSince;
            // Somebody is in it (this loop already knows whether the room has pods, which is the
            // router's only way to tell - traffic into a room never reaches it). That is a use, so the
            // room's clock is pushed forward here, on every read, rather than only when the sweep
            // happens to look: otherwise its countdown would run to zero and jump back, and a room
            // somebody is in would look like one about to be deleted.
            //
            // Nothing is asked of the room itself. The router used to fetch its session from here,
            // and that request of its own kept the pod awake - so a listed room could never go idle,
            // because being listed was itself a use, and its state was never what the view was shown.
            // The room reports its own session when it changes (NHttpServer::RoomSessionPush), which
            // is where the stored snapshot comes from.
            Touch(name);
          }
        }
      }

    }
    catch (const std::exception &) {
    }
  }
  for (const auto & name : stale) {
    NLogInfo("[room] dropping %s: Service no longer exists", name.c_str());
    {
      std::lock_guard<std::mutex> lock(fMutex);
      fRooms.erase(name);
      fRoomLive.erase(name);
    }
    Request("DELETE", RoutePath(name));
  }
  if (!stale.empty()) {
    // Also drop them from this response: reconciling on read should not report
    // a room it just found gone.
    json live = json::array();
    for (auto & room : rooms) {
      if (std::find(stale.begin(), stale.end(), room.value("name", "")) == stale.end()) live.push_back(room);
    }
    rooms = live;
  }

  // The capacity snapshot is shared for NDMSPC_ROOM_CAPACITY_TTL, but the room starts and stops that
  // change what it can fit are exactly what a listing observes. When the active count moves, drop the
  // snapshot before the idle rooms are weighed: a room that started must not leave the others reading
  // idle - and Enter enabled - for the rest of the TTL, which is what a view coming back to the list
  // saw. The next ProbeCapacity rebuilds it against the cluster as it is now.
  long activeRooms = 0;
  for (const auto & room : rooms) {
    if (room.value("active", false)) activeRooms += 1;
  }
  {
    std::lock_guard<std::mutex> lock(fCapacityMutex);
    if (activeRooms != fListedActiveRooms) {
      fListedActiveRooms = activeRooms;
      fCapacityAt        = 0;
    }
    if (!brief && fCapacity.is_object()) {
      // The snapshot is also only as current as the room pods it counted. A leaving pod that has gone
      // (or a new one that has started leaving) changes what the idle rooms can fit, and the active
      // count above does not move for it. Compare the rooms' terminating reservations with the ones
      // the snapshot was built from and drop it when they differ.
      // Bind the object before iterating: `value()` returns a temporary, and an `items()` proxy into
      // it would outlive that temporary (the crash this replaces).
      const json termByRoom      = fCapacity.value("terminatingByRoom", json::object());
      json       cachedTerminating = json::object();
      for (const auto & [service, held] : termByRoom.items()) {
        if (service.rfind(fConfig.prefix, 0) != 0) continue;
        cachedTerminating[service] = held;
      }
      if (cachedTerminating != servingTerminating) fCapacityAt = 0;
    }
  }
  if (!brief) {
    for (auto & room : rooms) {
      const std::string name = room.value("name", "");
      try {
        // A room at zero is asleep: the next request into it is what wakes it, and this is where the
        // router can say whether there is anywhere to wake it to - a pod an attempted wake left
        // Pending, or a cluster whose free capacity cannot fit the room's size. Only asked of an idle
        // room, and the capacity snapshot is cached, so a healthy list costs nothing extra. A room with
        // no profile has no size to weigh, but a refused pod is still worth reporting (an older room,
        // or a deployment that defines none).
        const auto verdict    = unschedulableByRoom.find(name);
        const bool hasVerdict = verdict != unschedulableByRoom.end();
        if (room.contains("replicas") && room.value("replicas", 0) == 0 &&
            (hasVerdict || !room.value("profile", std::string()).empty())) {
          NRoomState state;
          {
            std::lock_guard<std::mutex> lock(fMutex);
            const auto                  it = fRooms.find(name);
            if (it != fRooms.end()) state = it->second;
          }
          const json capacity =
              state.profile.empty() ? json::object() : ProbeCapacity(state.profile);
          const json probe = WakeProbe(state, hasVerdict ? verdict->second : std::string(), capacity,
                                       startingByRoom.count(name) > 0);
          if (!probe.empty()) {
            const bool wakeable = probe.value("wakeable", false);
            room["wakeable"]      = wakeable;
            room["wakeWaiting"]   = probe.value("wakeWaiting", false);
            room["wakeCheckedAt"] = probe.value("checkedAt", 0L);
            if (!wakeable) {
              room["wakeError"] = probe.value("error", "");
              // A refused pod means a wake is already in flight: the room is starting, not idle. The
              // capacity prediction alone is an advisory, not a state: an idle room stays idle.
              if (probe.value("waiting", false)) {
                room["state"] = "pending";
                room["error"] = probe.value("error", "");
                room["code"]  = probe.value("code", std::string(kNoCapacity));
              }
            }
          }
        }
      }
      catch (const std::exception &) {
      }
      // Remember what this read found: a push (`_brief`) reuses it instead of asking the cluster again.
      {
        std::lock_guard<std::mutex> lock(fMutex);
        fRoomLive[name] = room;
      }
    }
  }

  out["result"]              = "success";
  out["payload"]["rooms"]    = rooms;
  out["payload"]["ttl"]      = fConfig.idleTtlSec;
  out["payload"]["pendingTtl"] = fConfig.pendingTtlSec;
  // Which router process answered. A view polls through the route, but a socket can outlive a
  // rollout on the old pod; the old and new registries can disagree (one still calls a room
  // pending that the other has already converged), and a view that applied both would blink.
  out["payload"]["instance"] = fRouterId;
  // Whether this caller was treated as an admin. A view can then say why the list is wider than the
  // caller's own rooms - or that it is not - without keeping a second copy of the admin list that
  // could drift from this one.
  out["payload"]["admin"] = IsAdmin(identity);
  // Whether this caller is a guest (read-only), so a rooms view runs read-only without asking again.
  out["payload"]["guest"] = GuestCaller(identity);

  // The sizes this deployment offers, so a client can let a user choose one without knowing the
  // names: the same skeleton the rooms are created from. A skeleton without profiles - a deployment
  // that offers no sizes - simply reports none, and the choice is not shown at all. A push does not
  // read it: the view already has it from an earlier poll, and it does not change.
  if (!brief) {
    json        skeleton;
    std::string skeletonError;
    if (Skeleton(skeleton, skeletonError)) {
      const json profiles = skeleton.value("profiles", json::object());
      if (profiles.is_object() && !profiles.empty()) {
        out["payload"]["profiles"]       = profiles;
        out["payload"]["defaultProfile"] = skeleton.value("defaultProfile", std::string());
      }
      // The image tags a room may be rolled onto (room/upgrade), and the deployment's current one, so a
      // view can offer an update/revert without knowing the tags in advance. A room's own tag is on the
      // room itself (`imageTag`), which is what a view compares against `currentTag` to say one is due.
      // The list is the skeleton's `imageTags` (the deployment's configured history) with the current tag
      // first; it never grows on its own from the revisions the router or a room has rolled.
      const json tags = NRoomRouter::ImageTags(skeleton);
      if (!tags.empty()) {
        out["payload"]["imageTags"] = tags;
        const std::string image = NdmspcRoomImage(skeleton);
        if (!image.empty()) {
          out["payload"]["currentTag"] = NdmspcImageTag(image);
          // The image itself, not only the tag it ends in: two images can carry the same tag (a re-pushed
          // `latest`, a reused `local`), and a view comparing tags alone would then call a room current
          // while the router - which compares images, see the adopt pass - would still roll it.
          out["payload"]["currentImage"] = image;
        }
      }
    }
    else {
      NLogWarning("[room] cannot report the room profiles: %s", skeletonError.c_str());
    }
  }

  const auto listMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - listStarted)
                          .count();
  if (listMs >= 500) {
    NLogWarning("[room] room/list took %lld ms (%zu room(s))", static_cast<long long>(listMs), rooms.size());
  }
}

// ===========================================================================
//  room/capacity
// ===========================================================================
namespace {
/// @brief Adds what a set of containers declares on one side: `requests` (what they reserve) or
///        `limits` (the most they may reach).
///
/// A container that declares nothing on that side contributes nothing, and a quantity nobody can read
/// is counted as nothing: the answer reports what was asked for, never a guess.
void AddResources(long & cpuMillis, long & bytes, const json & containers, const char * side)
{
  if (!containers.is_array()) return;
  for (const auto & container : containers) {
    if (!container.is_object()) continue;
    const json declared = container.value("resources", json::object()).value(side, json::object());
    if (!declared.is_object()) continue;
    cpuMillis += NRoomRouter::CpuMillis(declared.value("cpu", std::string()));
    bytes += NRoomRouter::Bytes(declared.value("memory", std::string()));
  }
}

/// @brief The amounts every figure in room/capacity is written as, in their base units.
json Amounts(long cpuMillis, long bytes)
{
  return json{{"cpuMillis", cpuMillis}, {"memBytes", bytes}};
}
} // namespace

// What the cluster has to give, and what everything on it already reserves.
//
// The same payload serves ndmspc/room/capacity and the wake probe, so it is built here once and cached
// for NDMSPC_ROOM_CAPACITY_TTL: reading every node and every pod is the expensive part, and a view - and
// every idle room's probe - asks the same question over and over.
json NRoomRouter::CapacityReport(bool force)
{
  if (!force && fConfig.capacityCacheSec > 0) {
    std::lock_guard<std::mutex> lock(fCapacityMutex);
    if (fCapacityAt > 0 && NdmspcRoomNow() - fCapacityAt < fConfig.capacityCacheSec) {
      json cached     = fCapacity;
      cached["cached"] = true;
      return cached;
    }
  }

  // The handler's shape, so the body below stays the one place that reads the cluster's arithmetic.
  json out;
  out["payload"] = json::object();

  // What the cluster has to give: `allocatable` is the number the scheduler counts, and the ceiling
  // a room's requests have to fit under.
  bool       nodesRead = false;
  long       allocCpu  = 0;
  long       allocMem  = 0;
  json       perNode   = json::array();
  const auto nodes     = Request("GET", "/api/v1/nodes");
  if (nodes.status == 200) {
    try {
      const json items = json::parse(nodes.body).value("items", json::array());
      for (const auto & node : items) {
        const json allocatable = node.value("status", json::object()).value("allocatable", json::object());
        const long cpu         = NRoomRouter::CpuMillis(allocatable.value("cpu", std::string()));
        const long mem         = NRoomRouter::Bytes(allocatable.value("memory", std::string()));
        allocCpu += cpu;
        allocMem += mem;
        perNode.push_back(json{{"name", node.value("metadata", json::object()).value("name", "")},
                               {"allocatable", Amounts(cpu, mem)}});
      }
      nodesRead = true;
    }
    catch (const std::exception &) {
      nodesRead = false;
      allocCpu  = 0;
      allocMem  = 0;
      perNode   = json::array();
    }
  }

  // What is already spoken for: every pod, not only this namespace's, because a room lands wherever
  // the scheduler finds room and everything else on the cluster is competing for the same nodes.
  bool        podsRead = false;
  long        reqCpu   = 0;
  long        reqMem   = 0;
  long        limCpu   = 0;
  long        limMem   = 0;
  long        roomCpu  = 0;
  long        roomMem  = 0;
  long        roomLimCpu = 0;
  long        roomLimMem = 0;
  long        termCpu    = 0;
  long        termMem    = 0;
  long        termLimCpu = 0;
  long        termLimMem = 0;
  long        termCount  = 0;
  json        byNode   = json::object();
  json        termByNode = json::object();
  json        termByService = json::object();
  std::map<std::string, bool> roomServices;
  const auto  pods = Request("GET", "/api/v1/pods");
  if (pods.status == 200) {
    try {
      const json clusterPods = json::parse(pods.body).value("items", json::array());
      for (const auto & pod : clusterPods) {
        // A pod that has finished holds nothing: counting it would inflate what is reserved.
        const std::string phase = pod.value("status", json::object()).value("phase", std::string());
        if (phase == "Succeeded" || phase == "Failed") continue;

        const json        meta   = pod.value("metadata", json::object());
        const std::string service = meta.value("labels", json::object()).value("serving.knative.dev/service", std::string());

        // A pod on its way out still holds its reservation: the scheduler does not free it until it is
        // gone, so no room - including the one it belongs to - can be placed in that space yet. It
        // counts as `terminating`, which is what makes the blocked rooms read no capacity rather than
        // idle until it has actually released the resources.
        const bool terminating = meta.contains("deletionTimestamp");

        const json        spec = pod.value("spec", json::object());
        const std::string node = spec.value("nodeName", std::string());
        // A pod the scheduler has not placed holds nothing: counting it would understate what is free,
        // and it cannot block anything either. (A scheduled pod still counts while it is starting.)
        if (node.empty()) continue;

        long       cpu  = 0;
        long       mem  = 0;
        AddResources(cpu, mem, spec.value("containers", json::array()), "requests");
        reqCpu += cpu;
        reqMem += mem;

        // And the other side of the same declaration: what the pods may reach. Reservations decide
        // whether a room starts, ceilings decide how much it can take once it has.
        long limCpuPerPod = 0;
        long limMemPerPod = 0;
        AddResources(limCpuPerPod, limMemPerPod, spec.value("containers", json::array()), "limits");
        limCpu += limCpuPerPod;
        limMem += limMemPerPod;

        {
          const json held = byNode.value(node, json::object());
          // Both sides per node: what it reserves, and what it may reach. The second is what a fit by
          // ceilings has to subtract, the way the first is what a fit by reservations subtracts.
          byNode[node] = json{{"cpuMillis", held.value("cpuMillis", 0L) + cpu},
                              {"memBytes", held.value("memBytes", 0L) + mem},
                              {"limCpuMillis", held.value("limCpuMillis", 0L) + limCpuPerPod},
                              {"limMemBytes", held.value("limMemBytes", 0L) + limMemPerPod}};
        }

        if (terminating) {
          ++termCount;
          termCpu += cpu;
          termMem += mem;
          termLimCpu += limCpuPerPod;
          termLimMem += limMemPerPod;
          const json heldNode = termByNode.value(node, json::object());
          termByNode[node] = json{{"cpuMillis", heldNode.value("cpuMillis", 0L) + cpu},
                                  {"memBytes", heldNode.value("memBytes", 0L) + mem},
                                  {"limCpuMillis", heldNode.value("limCpuMillis", 0L) + limCpuPerPod},
                                  {"limMemBytes", heldNode.value("limMemBytes", 0L) + limMemPerPod}};
          if (!service.empty()) {
            const json heldService = termByService.value(service, json::object());
            termByService[service] = Amounts(heldService.value("cpuMillis", 0L) + cpu,
                                              heldService.value("memBytes", 0L) + mem);
          }
        }

        // The label Knative puts on a room's pods (and on the sidecar beside them): what the rooms
        // reserve, sidecars included - which is what a room really costs the cluster. The entry
        // Service is a Knative Service too, so a pod only counts as a room when the router named it
        // like one: counting the router itself would be a lie about what the rooms cost.
        if (!service.empty() && service.rfind(fConfig.prefix, 0) == 0) {
          roomCpu += cpu;
          roomMem += mem;
          roomLimCpu += limCpuPerPod;
          roomLimMem += limMemPerPod;
          roomServices[service] = true;
        }
      }
      podsRead = true;
    }
    catch (const std::exception &) {
      podsRead = false;
      reqCpu   = 0;
      reqMem   = 0;
      roomCpu  = 0;
      roomMem  = 0;
      byNode   = json::object();
    }
  }

  out["result"] = "success";
  if (nodesRead) {
    out["payload"]["nodes"]       = static_cast<int>(perNode.size());
    out["payload"]["allocatable"] = Amounts(allocCpu, allocMem);
  }
  if (podsRead) {
    // Both sides of what the cluster has been promised: what the pods reserve, and the most they may
    // reach. A client can show either; `free` below is about reservations, because that is what the
    // scheduler places.
    out["payload"]["requests"] = Amounts(reqCpu, reqMem);
    out["payload"]["limits"]   = Amounts(limCpu, limMem);
    out["payload"]["rooms"]    = json{{"count", static_cast<int>(roomServices.size())},
                                      {"requests", Amounts(roomCpu, roomMem)},
                                      {"limits", Amounts(roomLimCpu, roomLimMem)}};
    out["payload"]["other"]    = json{{"requests", Amounts(reqCpu - roomCpu, reqMem - roomMem)},
                                      {"limits", Amounts(limCpu - roomLimCpu, limMem - roomLimMem)}};
    // The pods on their way out: their reservations are still held (the scheduler counts them), which
    // is what makes another room wait rather than idle. `terminatingByRoom` names the Services, so a
    // probe can tell its own leaving pod from the others'.
    out["payload"]["terminating"] = json{{"count", termCount},
                                         {"requests", Amounts(termCpu, termMem)},
                                         {"limits", Amounts(termLimCpu, termLimMem)}};
    if (!termByService.empty()) out["payload"]["terminatingByRoom"] = termByService;
  }
  if (nodesRead && podsRead) {
    out["payload"]["free"] = Amounts(std::max(0L, allocCpu - reqCpu), std::max(0L, allocMem - reqMem));

    // Per node too, because what is free across the cluster is not what one room can use: 4 GiB free
    // spread as 2 + 2 starts nothing, and only the biggest node's free predicts that.
    for (auto & node : perNode) {
      const std::string name = node.value("name", std::string());
      const json        used = byNode.value(name, json::object());
      const long cpu = used.value("cpuMillis", 0L);
      const long mem = used.value("memBytes", 0L);
      node["requests"] = Amounts(cpu, mem);
      node["free"]     = Amounts(std::max(0L, node["allocatable"].value("cpuMillis", 0L) - cpu),
                                 std::max(0L, node["allocatable"].value("memBytes", 0L) - mem));
    }
    out["payload"]["perNode"] = perNode;

    // How many more rooms of each profile could still start. A room has to fit on *one* node, so this
    // is the biggest free node against what a profile asks for - and the tighter of a profile's two
    // requests is what limits it, which is what a user needs in order to choose a size.
    long bestCpu = 0;
    long bestMem = 0;
    long bestLimCpu = 0;
    long bestLimMem = 0;
    for (const auto & node : perNode) {
      bestCpu = std::max(bestCpu, node["free"].value("cpuMillis", 0L));
      bestMem = std::max(bestMem, node["free"].value("memBytes", 0L));

      // The same node's headroom by ceilings: what it can give minus the limits its pods declare. A
      // room that never reaches its limit costs less than this says, which is what "if every room
      // peaked at once" means.
      const json held = byNode.value(node.value("name", std::string()), json::object());
      bestLimCpu = std::max(bestLimCpu, std::max(0L, node["allocatable"].value("cpuMillis", 0L) -
                                                          held.value("limCpuMillis", 0L)));
      bestLimMem = std::max(bestLimMem, std::max(0L, node["allocatable"].value("memBytes", 0L) -
                                                          held.value("limMemBytes", 0L)));
    }

    json        skeleton;
    std::string skeletonError;
    json        fits      = json::object();
    json        fitsNoTerm = json::object();
    if (Skeleton(skeleton, skeletonError)) {
      json byRequests = json::object();
      json byLimits   = json::object();
      // Bound to a name: `value()` returns a temporary, and a range-for over one iterates memory that
      // is already gone - it survives by luck in a test and segfaults in a release build.
      const json offered = skeleton.value("profiles", json::object());

      // Each side against what it costs on that side: a room's reservations against the node's
      // reservations-headroom, its ceilings against the node's ceilings-headroom.
      const auto fit = [](long freeCpu, long freeMem, const json & ask) {
        const long cpu = NRoomRouter::CpuMillis(ask.value("cpu", std::string()));
        const long mem = NRoomRouter::Bytes(ask.value("memory", std::string()));
        if (cpu <= 0 || mem <= 0) return json::object(); // a size that asks for nothing constrains nothing

        const long byCpu = freeCpu / cpu;
        const long byMem = freeMem / mem;
        return json{{"count", std::min(byCpu, byMem)}, {"limitedBy", byCpu <= byMem ? "cpu" : "memory"}};
      };

      for (const auto & profile : offered.items()) {
        std::string profileError;
        const json  declared = NRoomRouter::ProfileResources(skeleton, profile.key(), profileError);

        const json requested = fit(bestCpu, bestMem, declared.value("requests", json::object()));
        if (!requested.empty()) byRequests[profile.key()] = requested;
        const json limited = fit(bestLimCpu, bestLimMem, declared.value("limits", json::object()));
        if (!limited.empty()) byLimits[profile.key()] = limited;
      }

      if (!byRequests.empty() || !byLimits.empty()) {
        fits = json{{"requests", byRequests}, {"limits", byLimits}};
      }

      // The same arithmetic with the terminating pods' reservations given back: a room that does not fit
      // now but would fit once they are gone is **waiting for them**, not out of room. The probe uses
      // this to say so, and the room then reads waiting rather than idle.
      if (termCount > 0) {
        long bestCpuNo = 0;
        long bestMemNo = 0;
        long bestLimCpuNo = 0;
        long bestLimMemNo = 0;
        for (const auto & node : perNode) {
          const std::string name = node.value("name", std::string());
          const json        used = byNode.value(name, json::object());
          const json        term = termByNode.value(name, json::object());
          const long usedCpu = std::max(0L, used.value("cpuMillis", 0L) - term.value("cpuMillis", 0L));
          const long usedMem = std::max(0L, used.value("memBytes", 0L) - term.value("memBytes", 0L));
          const long usedLimCpu =
              std::max(0L, used.value("limCpuMillis", 0L) - term.value("limCpuMillis", 0L));
          const long usedLimMem =
              std::max(0L, used.value("limMemBytes", 0L) - term.value("limMemBytes", 0L));
          const long allocCpu = node["allocatable"].value("cpuMillis", 0L);
          const long allocMem = node["allocatable"].value("memBytes", 0L);
          bestCpuNo    = std::max(bestCpuNo, std::max(0L, allocCpu - usedCpu));
          bestMemNo    = std::max(bestMemNo, std::max(0L, allocMem - usedMem));
          bestLimCpuNo = std::max(bestLimCpuNo, std::max(0L, allocCpu - usedLimCpu));
          bestLimMemNo = std::max(bestLimMemNo, std::max(0L, allocMem - usedLimMem));
        }

        json byRequestsNo = json::object();
        json byLimitsNo   = json::object();
        for (const auto & profile : offered.items()) {
          std::string profileError;
          const json  declared = NRoomRouter::ProfileResources(skeleton, profile.key(), profileError);
          const json  requested = fit(bestCpuNo, bestMemNo, declared.value("requests", json::object()));
          if (!requested.empty()) byRequestsNo[profile.key()] = requested;
          const json limited = fit(bestLimCpuNo, bestLimMemNo, declared.value("limits", json::object()));
          if (!limited.empty()) byLimitsNo[profile.key()] = limited;
        }
        if (!byRequestsNo.empty() || !byLimitsNo.empty()) {
          fitsNoTerm = json{{"requests", byRequestsNo}, {"limits", byLimitsNo}};
        }
      }
    }
    if (!fits.empty()) out["payload"]["fits"] = fits;
    if (!fitsNoTerm.empty()) out["payload"]["fitsWithoutTerminating"] = fitsNoTerm;
  }

  // Whether these numbers cover the whole cluster. They are gathered from what this router is allowed
  // to read, so a missing permission answers with less rather than with something invented - the same
  // rule that keeps a room working when pods cannot be listed.
  out["payload"]["complete"]  = nodesRead && podsRead;
  out["payload"]["checkedAt"] = NdmspcRoomNow();
  out["payload"]["cached"]    = false;

  {
    std::lock_guard<std::mutex> lock(fCapacityMutex);
    fCapacity   = out["payload"];
    fCapacityAt = out["payload"]["checkedAt"].get<long>();
  }
  return out["payload"];
}

json NRoomRouter::ProbeCapacity(const std::string & profile)
{
  json capacity = CapacityReport(/*force=*/false);
  if (profile.empty() || !capacity.value("complete", false)) return capacity;

  const json fit = capacity.value("fits", json::object())
                       .value("requests", json::object())
                       .value(profile, json::object());
  if (fit.empty() || fit.value("count", 1L) > 0) return capacity;

  // It says nothing fits. That is the answer a view turns into "no capacity", and it is exactly the
  // answer that goes stale seconds after a room goes idle - so a snapshot older than this is rebuilt
  // before it is believed. Bounded on purpose: a genuinely full cluster rebuilds once per window, not
  // once per idle room.
  constexpr long kProbeFreshSec = 5;
  const long     checkedAt      = capacity.value("checkedAt", 0L);
  if (checkedAt > 0 && NdmspcRoomNow() - checkedAt < kProbeFreshSec) return capacity;
  return CapacityReport(/*force=*/true);
}

void NRoomRouter::HandleCapacity(const std::string & method, json & in, json & out)
{
  NoteUi(in);
  (void)in;
  if (method.find("GET") == std::string::npos) {
    out["result"] = "failure";
    out["error"]  = "Unsupported HTTP method for room/capacity";
    return;
  }

  // Always fresh: this is an explicit question about the cluster as it stands, and the answer is what a
  // capacity panel shows. The cached snapshot is for the wake probe, which asks on every list and
  // status read of every idle room - an implicit question that can afford to be seconds old.
  out["result"]  = "success";
  out["payload"] = CapacityReport(/*force=*/true);
}

// Whether an idle room could be started now, and why not when it could not.
//
// The room itself is never asked: a request of the router's own would wake it, which is exactly what
// this is trying to predict. A pod the scheduler has already refused wins when one exists (a wake that
// was tried and is stuck Pending); otherwise the cluster's free capacity is weighed against the room's
// profile - the same arithmetic ndmspc/room/capacity reports as `fits`, cached for the same TTL.
json NRoomRouter::WakeProbe(const NRoomState & room, const std::string & unschedulable, const json & capacity,
                            bool starting)
{
  if (!fConfig.wakeProbe) return json::object();

  json probe;
  probe["checkedAt"] = NdmspcRoomNow();

  if (!unschedulable.empty()) {
    probe["wakeable"] = false;
    probe["waiting"]  = true; // a wake was tried and its pod is stuck: the room is starting, not idle
    probe["code"]     = kNoCapacity;
    probe["error"]    = NRoomRouter::UnschedulableError(unschedulable);
    return probe;
  }

  // A room with no size of its own declares no requests, so no capacity arithmetic can say whether it
  // fits: leave the answer out rather than invent one.
  if (room.profile.empty()) return json::object();

  // Only a complete snapshot can answer: half the cluster's numbers would make "nothing fits" a lie.
  if (!capacity.value("complete", false)) return json::object();

  const json fits = capacity.value("fits", json::object()).value("requests", json::object());
  const json fit  = fits.value(room.profile, json::object());
  if (fit.empty()) return json::object();

  const long count = fit.value("count", 0L);
  probe["wakeable"] = count > 0;
  if (count <= 0) {
    // The room still has a pod of its own that the scheduler has placed but is not running yet: the
    // arithmetic is counting it against the room it belongs to, so it cannot be the reason to call the
    // room unstartable (that pod *is* the start).
    if (starting) {
      probe["wakeable"] = true;
      return probe;
    }
    // The room would fit once the pods on their way out are gone: it is waiting for **other** rooms to
    // finish terminating, not out of room. That is a wait to show as waiting, not an idle room.
    const json noTerm = capacity.value("fitsWithoutTerminating", json::object())
                            .value("requests", json::object())
                            .value(room.profile, json::object());
    if (noTerm.value("count", 0L) > 0) {
      probe["wakeable"]    = false;
      // Held by pods on their way out, not a start in flight: the room is still idle and cannot be
      // entered - no capacity - so it must not be reported as pending/waiting. The reason says why.
      probe["wakeWaiting"] = true;
      probe["code"]        = kNoCapacity;
      probe["error"]       = "waiting for pods to finish terminating - the cluster has room once they "
                             "are gone";
      return probe;
    }
    probe["code"]  = kNoCapacity;
    probe["error"] = "no node has room for a '" + room.profile + "' room right now (" +
                     fit.value("limitedBy", std::string("capacity")) +
                     " is what runs out) - it starts by itself once capacity frees";
  }
  return probe;
}

// ===========================================================================
//  room/close
// ===========================================================================
void NRoomRouter::HandleClose(const std::string & method, json & in, json & out)
{
  if (method.find("DELETE") == std::string::npos) {
    out["result"] = "failure";
    out["error"]  = "Unsupported HTTP method for room/close";
    return;
  }

  NoteUi(in);

  const std::string id = RequestId(in);
  if (id.empty()) {
    out["result"] = "failure";
    out["error"]  = "Missing room id";
    return;
  }

  // Deleting someone else's room is not this caller's to do: adopt first, because a router that has
  // just started has not read the cluster back yet and would take an unread room for nobody's.
  Adopt();

  const NRequestIdentity identity = RequestIdentity(in);
  if (RefuseGuest(identity, out)) return;
  const NRoomRef         ref      = Resolve(id, identity);
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(ref.name);
    if (it != fRooms.end() && !MaySee(it->second, identity)) {
      out["result"] = "failure";
      out["code"]   = kNotOwner;
      out["error"]  = NRoomRouter::NotOwnerMessage(ref.value, it->second.owner);
      return;
    }
  }

  std::string owner, profile, image;
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(ref.name);
    if (it != fRooms.end()) {
      owner   = it->second.owner;
      profile = it->second.profile;
      image   = it->second.image;
    }
  }

  CloseRoom(ref.value); // a room that is being created is cancelled on the way out
  fStats.RoomEvent("close", ref.value, owner, profile, image, image.empty() ? "" : NdmspcImageTag(image),
                   NdmspcServerVersion(), "");
  // A watcher sees it gone now: the watch thread is woken to publish it.
  PublishNow();
  out["result"]  = "success";
  out["payload"]["room"] = ref.value;
  out["payload"]["name"] = ref.name;
}

// ===========================================================================
//  ndmspc/room/state
// ===========================================================================
void NRoomRouter::HandleState(const std::string & method, json & in, json & out)
{
  const std::string id = RequestId(in);
  if (id.empty()) {
    out["result"] = "failure";
    out["error"]  = "Missing room id (send it in the body, not in the query)";
    return;
  }
  const std::string name = NRoomRouter::RoomName(fConfig, id);

  // The room's own credential, not a user's. This channel is internal - the room reports its
  // session and fetches it back - so the caller is the room itself, and the read-write token it
  // was created with is what says so. A room the router does not know (a report that arrives
  // before the router has adopted it after a restart) and one created without tokens are let
  // through as they always were: there is nothing to check those against.
  const json        query     = NdmspcRoomMember(in, "_query");
  const std::string presented = query.is_string() ? NRoomAccess::TokenFromQuery(query.get<std::string>()) : std::string();
  const json        access    = RoomAccess(name);
  const std::string expected  = access.is_object() ? access.value(NRoomAccess::kReadWrite, std::string()) : std::string();
  if (!expected.empty() && presented != expected) {
    out["result"] = "failure";
    out["error"]  = presented.empty() ? "The room's access token is required to report or fetch its session"
                                      : "The room's access token does not match this room";
    NLogWarning("[room] refused a session request for %s: the room's access token %s", name.c_str(),
                presented.empty() ? "is missing" : "does not match");
    return;
  }

  const bool isPost   = method.find("POST") != std::string::npos;
  const bool isGet    = method.find("GET") != std::string::npos;
  const json snapshot = (in.is_object() && in.contains("snapshot")) ? in["snapshot"] : json();

  // The room also reports its usage on this channel - the websocket users it sees and their
  // client versions - so the router records room sessions without having to reach into the room.
  if (isPost && in.is_object() && in.contains("usage")) {
    const int recorded = fStats.RecordUsage(in["usage"]);
    out["result"]          = "success";
    out["payload"]["room"] = id;
    out["payload"]["name"] = name;
    out["payload"]["recorded"] = recorded;
    return;
  }

  if (isPost && snapshot.is_object() && !snapshot.empty()) {
    const std::string text = Ndmspc::NRoomSession::Encode(snapshot);
    if (text.empty()) {
      out["result"] = "failure";
      out["error"]  = "The session snapshot is empty or too large to store";
      return;
    }
    StoreSnapshot(name, id, text);
    NLogInfo("[room] %s reported its session (file '%s')", name.c_str(),
             snapshot.value("file", std::string()).c_str());
    out["result"]          = "success";
    out["payload"]["room"] = id;
    out["payload"]["name"] = name;
    return;
  }

  if (isPost || isGet) {
    const std::string text         = Snapshot(name, id);
    json              stored;
    const bool        hasSnapshot = Ndmspc::NRoomSession::Decode(text, stored);
    out["result"]                 = "success";
    out["payload"]["room"]        = id;
    out["payload"]["name"]        = name;
    out["payload"]["hasSnapshot"] = hasSnapshot;
    if (hasSnapshot) out["payload"]["snapshot"] = stored;
    return;
  }

  out["result"] = "failure";
  out["error"]  = "Unsupported HTTP method for ndmspc/room/state";
}

// ===========================================================================
//  room/clear
// ===========================================================================
void NRoomRouter::HandleClear(const std::string & method, json & in, json & out)
{
  NoteUi(in);
  if (method.find("DELETE") == std::string::npos) {
    out["result"] = "failure";
    out["error"]  = "Unsupported HTTP method for room/clear";
    return;
  }

  const std::string id = RequestId(in);
  if (id.empty()) {
    out["result"] = "failure";
    out["error"]  = "Missing room id (send it in the body as {\"room\": \"<id>\"})";
    return;
  }

  // Like room/close: adopt first, because a router that has just started has not read the cluster back
  // yet and would take an unread room for nobody's - so only the owner (or an admin) clears a session.
  Adopt();

  const NRequestIdentity identity = RequestIdentity(in);
  if (RefuseGuest(identity, out)) return;
  const NRoomRef         ref      = Resolve(id, identity);
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(ref.name);
    if (it != fRooms.end() && !MaySee(it->second, identity)) {
      out["result"] = "failure";
      out["code"]   = kNotOwner;
      out["error"]  = NRoomRouter::NotOwnerMessage(ref.value, it->second.owner);
      return;
    }
    // The registry copy goes, and the Service annotation with it, so a router restart cannot bring the
    // cleared session back. The room's own id and size are left alone: only the session is forgotten.
    if (it != fRooms.end()) it->second.snapshot.clear();
  }

  std::string error;
  if (!ClearAnnotation(ref.name, kNRoomStateAnnotation, error)) {
    NLogWarning("[room] cannot clear the session of %s: %s", ref.name.c_str(), error.c_str());
  }

  // And the room itself, when it is up: it holds its session in memory and reports it to the router again
  // after its next change (a room reports on every POST and PATCH - see NHttpServer::RoomSessionPush), so
  // forgetting only the stored copy was undone by the very next thing anybody did in the room, which is
  // what "cleared, and nothing happened" looked like. Only a room that is actually running: an idle one
  // has nothing in memory to forget - its next wake reads the snapshot this just cleared - and the
  // request would only start its pod.
  //
  // Waited on rather than handed to a worker: the answer has to say whether the running room actually
  // forgot its session, or a "cleared" that left every object and file in place - and so reported a
  // clean clear that never happened - is exactly what cannot be trusted. The call is bounded, so a
  // room that has gone unresponsive cannot hold the router (which serves one request at a time) for
  // the default read timeout.
  NRoomState cleared;
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(ref.name);
    if (it != fRooms.end() && !it->second.preparing) cleared = it->second;
  }
  if (!cleared.revision.empty() && RoomInUse(cleared)) {
    const std::string revision = cleared.revision;
    const std::string token    = cleared.tokenRw;
    Ndmspc::NHttpRequest http;
    http.SetTimeout(3000, 5000);
    std::string resetError;
    if (!Ndmspc::NRoomSession::Reset(http, RoomBaseUrl(revision), resetError, token)) {
      NLogWarning("[room] could not ask %s to forget its session: %s", revision.c_str(), resetError.c_str());
      // The stored copy is gone, but the running room kept what it held (its objects and files are
      // still there): say so rather than report a clean clear that did not happen.
      out["warning"]         = "the running room could not be told to forget its session: " + resetError;
      out["payload"]["live"] = false;
    }
    else {
      NLogInfo("[room] %s was told to forget its session", revision.c_str());
      out["payload"]["live"] = true;
    }
  }

  NLogInfo("[room] %s: cleared its stored session", ref.name.c_str());
  // A view watching this room's session sees it go now rather than at the next tick.
  PublishNow();

  out["result"]          = "success";
  out["payload"]["room"] = ref.value;
  out["payload"]["name"] = ref.name;
}

// ===========================================================================
//  room/backup
// ===========================================================================
void NRoomRouter::HandleBackup(const std::string & method, json & in, json & out)
{
  NoteUi(in);
  if (method.find("GET") == std::string::npos && method.find("POST") == std::string::npos) {
    out["result"] = "failure";
    out["error"]  = "Unsupported HTTP method for room/backup";
    return;
  }

  const NRoomConfig &   cfg      = fConfig;
  const NRequestIdentity identity = RequestIdentity(in);

  // What is exported is what the registry holds: adopt first, or a router that has just started
  // exports an empty document - and the rooms it is supposed to back up look like they never existed.
  Adopt();

  // A request may name one room, which is what a room's own export asks for: the answer is a document
  // holding that room alone, so one format serves a single room (what room/import takes) and the whole
  // set. A room that is not there, or is not this caller's to see, is refused rather than answered
  // with a document that quietly holds nothing.
  const std::string wantedId = RequestId(in);

  std::string       wantedName;
  if (!wantedId.empty()) {
    const NRoomRef ref = Resolve(wantedId, identity);
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(ref.name);
    if (it == fRooms.end()) {
      out["result"] = "failure";
      out["code"]   = kUnknownRoom;
      out["error"]  = "No room '" + wantedId + "' is tracked here";
      return;
    }
    if (!MaySee(it->second, identity)) {
      out["result"] = "failure";
      out["code"]   = kNotOwner;
      out["error"]  = NRoomRouter::NotOwnerMessage(ref.value, it->second.owner);
      return;
    }
    wantedName = ref.name;
  }

  // Copy the registry under the lock, then read each session outside it. A caller exports the rooms
  // it may see: an admin exports all of them, and anyone else their own.
  std::vector<NRoomState> rooms;
  {
    std::lock_guard<std::mutex> lock(fMutex);
    for (const auto & entry : fRooms) {
      if (!wantedName.empty() && entry.first != wantedName) continue;
      if (!MaySee(entry.second, identity)) continue;
      rooms.push_back(entry.second);
    }
  }

  json document;
  document["version"]             = 1;
  document["createdAt"]           = NdmspcRoomNow();
  document["router"]["namespace"] = cfg.ns;
  document["router"]["prefix"]    = cfg.prefix;
  document["router"]["param"]     = cfg.param;
  document["router"]["ttl"]       = cfg.idleTtlSec;
  document["rooms"]               = json::array();

  for (const auto & room : rooms) {
    json entry;
    entry["room"]     = room.value;
    entry["name"]     = room.name;
    entry["revision"] = room.revision; // informational: recomputed when the room is restored
    entry["lastSeen"] = room.lastSeen; // informational: reset when the room is restored

    // The size it was created at and the image it is pinned to. Informational for a whole-set restore,
    // which re-creates every room from the deployment's current skeleton; room/import reads them to
    // recreate a room as the config had it.
    if (!room.profile.empty()) entry["profile"] = room.profile;
    // Carried with the room's own settings, so a backup/restore round trip keeps the lock: a room that
    // was told not to follow comes back that way.
    entry["autoUpdate"] = room.autoUpdate;
    if (!room.image.empty()) entry["image"] = room.image;

    // Carry the tokens, so that restoring hands out the same links again instead of quietly
    // minting new ones - which would roll the restored room's revision as well.
    const json access = NRoomRouter::AccessJson(room.tokenRw, room.tokenRo);
    if (!access.empty()) entry["access"] = access;

    // And the owner, so the room comes back as the same person's rather than as nobody's.
    if (!room.owner.empty()) entry["owner"] = room.owner;

    json       snapshot;
    const bool hasSnapshot = Ndmspc::NRoomSession::Decode(Snapshot(room.name, room.value), snapshot);
    if (hasSnapshot) entry["snapshot"] = snapshot;
    document["rooms"].push_back(std::move(entry));
  }

  NLogInfo("[room] exported %zu room(s)", rooms.size());
  out["result"]  = "success";
  out["payload"] = document;
}

// ===========================================================================
//  room/restore
// ===========================================================================
void NRoomRouter::HandleRestore(const std::string & method, json & in, json & out)
{
  NoteUi(in);
  if (method.find("POST") == std::string::npos) {
    out["result"] = "failure";
    out["error"]  = "Unsupported HTTP method for room/restore";
    return;
  }

  // The document is the request body itself, or under "document" (how the MCP tool carries it).
  const json document = in.is_object() && in.contains("document") ? NdmspcRoomMember(in, "document") : in;
  if (!document.is_object()) {
    out["result"] = "failure";
    out["error"]  = "Missing the restore document";
    return;
  }
  const json rooms = NdmspcRoomMember(document, "rooms");
  if (!rooms.is_array()) {
    out["result"] = "failure";
    out["error"]  = "Missing 'rooms' array in the restore document";
    return;
  }

  const int version = NdmspcRoomInt(document, "version", 1);
  if (version != 1) {
    out["result"] = "failure";
    out["error"]  = "Unsupported restore document version " + std::to_string(version);
    return;
  }

  const NRoomConfig & cfg    = fConfig;
  const json               router = NdmspcRoomMember(document, "router");
  if (router.is_object()) {
    const std::string param  = router.value("param", cfg.param);
    const std::string prefix = router.value("prefix", cfg.prefix);
    if (param != cfg.param || prefix != cfg.prefix) {
      out["result"] = "failure";
      out["error"]  = "The document came from a router configured differently (param '" + param +
                      "', prefix '" + prefix + "'); it would create wrongly named rooms here";
      return;
    }
  }

  json restored = json::array();
  json failed   = json::array();

  // Every room in the document is matched against the registry - to refuse one that belongs to
  // someone else, and to carry the owner and tokens the room already has. Adopt first, so a router
  // that has just started recognises the rooms that are already there instead of blanking them.
  Adopt();

  const NRequestIdentity identity = RequestIdentity(in);
  if (RefuseGuest(identity, out)) return;

  // `replace` deletes the rooms the document names that this router already tracks, so the document's
  // session is what comes back: a restore is additive otherwise, and a room that already has a file
  // open keeps it (`session: "live"`), which leaves a restore over a room in use changing nothing.
  // Only rooms this caller may see are touched - the same rule the loop below answers a restore with
  // - so a document naming someone else's room neither deletes it nor restores it.
  if (NRoomRouter::ReplaceFlag(in)) {
    for (const auto & entry : rooms) {
      if (!entry.is_object()) continue;
      const std::string id = entry.value("room", "");
      if (id.empty()) continue;

      const std::string name = NRoomRouter::RoomName(cfg, id);
      {
        std::lock_guard<std::mutex> lock(fMutex);
        const auto                  it = fRooms.find(name);
        if (it == fRooms.end()) continue;              // not tracked: the restore creates it
        if (!MaySee(it->second, identity)) continue;   // not this caller's to delete
      }
      NLogInfo("[room] replacing '%s': deleting it before restoring", id.c_str());
      CloseRoom(id); // cancels a creation still running for it, then deletes the Service
    }
  }

  for (const auto & entry : rooms) {
    if (!entry.is_object()) continue;
    const std::string id = entry.value("room", "");
    if (id.empty()) continue;

    // Take the document's owner and tokens first, so the room comes back as it was exported - the
    // same person's room, with the same links - rather than as a new one: the registry is what the
    // room's Service object is built from. A room that already exists and belongs to someone else is
    // not this caller's to restore.
    const json        owner     = NdmspcRoomMember(entry, "owner");
    const std::string ownerText = owner.is_string() ? owner.get<std::string>() : std::string();
    {
      const std::string           name = NRoomRouter::RoomName(cfg, id);
      std::lock_guard<std::mutex> lock(fMutex);
      const auto                  it = fRooms.find(name);
      if (it != fRooms.end() && !MaySee(it->second, identity)) {
        json refusal;
        refusal["room"]  = id;
        refusal["name"]  = name;
        refusal["code"]  = kNotOwner;
        refusal["error"] = NRoomRouter::NotOwnerMessage(id, it->second.owner);
        failed.push_back(std::move(refusal));
        continue;
      }
      NRoomState & state = fRooms[name];
      if (state.owner.empty() && !ownerText.empty()) state.owner = ownerText;
      const json access = NdmspcRoomMember(entry, "access");
      if (access.is_object() && !access.empty()) {
        if (state.tokenRw.empty()) state.tokenRw = access.value("rw", "");
        if (state.tokenRo.empty()) state.tokenRo = access.value("ro", "");
      }
    }

    // The document's session goes on the room before the room exists: the created Service carries it
    // (see EnsureWorker), so the room restores its whole combination tree as it comes up. Storing it
    // only afterwards is too late for a room — it asks for its session as it starts and gives up for
    // good when told there is none, which left only the live combination to be replayed.
    const json stored = NdmspcRoomMember(entry, "snapshot");
    if (stored.is_object() && !stored.empty()) {
      const std::string text = Ndmspc::NRoomSession::Encode(stored);
      if (!text.empty()) {
        std::lock_guard<std::mutex> lock(fMutex);
        fRooms[NRoomRouter::RoomName(cfg, id)].snapshot = text;
      }
    }

    json        payload;
    std::string error;
    // Blocking, and without a session replay: a restore has to be finished before it answers,
    // and the document's session is stored below and replayed by the call after that.
    Outcome     ensured = Outcome::Failed;
    std::string code;
    try {
      // No profile: a restored room is re-created from today's skeleton, so it takes the skeleton's
      // default unless it already had a size of its own.
      ensured = EnsureStart(id, /*profile=*/std::string(), /*image=*/std::string(), /*wait=*/true, Replay::None,
                            payload, error, code);
    }
    catch (const std::exception & e) {
      error   = std::string("cannot create the room: ") + e.what();
      code.clear();
      ensured = Outcome::Failed;
    }
    if (ensured != Outcome::Ready) {
      // A room the cluster cannot place is reported as not restored, with the scheduler's own reason:
      // nothing was replayed into it. Its snapshot is still kept, so the room comes back holding its
      // session when the convergence path finishes it (a room fetches its session as it wakes).
      const json snapshot = NdmspcRoomMember(entry, "snapshot");
      if (ensured == Outcome::Pending && snapshot.is_object() && !snapshot.empty()) {
        const std::string text = Ndmspc::NRoomSession::Encode(snapshot);
        if (!text.empty()) StoreSnapshot(NRoomRouter::RoomName(cfg, id), id, text);
      }
      NLogError("[room] restore of '%s' failed: %s", id.c_str(), error.c_str());
      json failure;
      failure["room"]  = id;
      failure["error"] = error;
      if (!code.empty()) failure["code"] = code;
      failed.push_back(std::move(failure));
      continue;
    }

    // Keep the session with the room: in the registry, on the Service annotation (so it
    // survives this process), and replayed into the room itself.
    const json snapshot = NdmspcRoomMember(entry, "snapshot");
    if (snapshot.is_object() && !snapshot.empty()) {
      const std::string text = Ndmspc::NRoomSession::Encode(snapshot);
      if (!text.empty()) StoreSnapshot(NRoomRouter::RoomName(cfg, id), id, text);
    }

    json session;
    ReplaySession(id, session); // left alone when the room already has a file open

    json done;
    done["room"]     = id;
    done["name"]     = payload.value("name", "");
    done["revision"] = payload.value("revision", "");
    done["session"]  = session.value("session", "");
    if (session.contains("restoreError")) {
      done["error"] = session["restoreError"];
      failed.push_back(std::move(done));
    }
    else {
      restored.push_back(std::move(done));
    }
  }

  NLogInfo("[room] restored %zu room(s), %zu failed", restored.size(), failed.size());
  // A watcher sees the restored rooms now: the watch thread is woken to publish it.
  PublishNow();
  out["result"]              = "success";
  out["payload"]["restored"] = restored;
  out["payload"]["failed"]   = failed;
}

/**
 * @brief A config turned into the entry room/import works with.
 *
 * A config (what room/config answers) is not a document: it holds the analysis - the file, the steps
 * that were run, the size, what was on screen - and nothing about a room. Turning it into the entry
 * room/import already understands is what makes the two take exactly the same path from here on: the
 * steps become the session's actions, the view becomes the session's state, and the size rides along.
 *
 * @param config The config.
 * @return The entry, holding a `snapshot` the room can be born with and the `profile` to create it at.
 */
static json NdmspcRoomConfigEntry(const json & config)
{
  json snapshot;
  snapshot["v"] = 1;

  const json file = NdmspcRoomMember(config, "file");
  if (file.is_string() && !file.get<std::string>().empty()) snapshot["file"] = file;

  json actions = json::array();
  for (const auto & step : NdmspcRoomMember(config, "steps")) {
    if (!step.is_object()) continue;
    const json name = NdmspcRoomMember(step, "action");
    if (!name.is_string() || name.get<std::string>().empty()) continue;
    json action;
    action["name"]   = name;
    const json params = NdmspcRoomMember(step, "params");
    action["in"]     = params.is_object() ? params : json::object();
    actions.push_back(std::move(action));
  }
  if (!actions.empty()) snapshot["actions"] = actions;

  const json view = NdmspcRoomMember(config, "view");
  if (view.is_object()) {
    const json sessions = NdmspcRoomMember(view, "sessions");
    if (sessions.is_object() && !sessions.empty()) snapshot["sessionNames"] = sessions;
    const json pads = NdmspcRoomMember(view, "pads");
    if (pads.is_object() && !pads.empty()) snapshot["pads"] = pads;
    const json point = NdmspcRoomMember(view, "point");
    if (point.is_array() && !point.empty()) snapshot["point"] = point;
  }

  json entry;
  entry["snapshot"] = snapshot;
  const json profile = NdmspcRoomMember(config, "profile");
  if (profile.is_string() && !profile.get<std::string>().empty()) entry["profile"] = profile;
  return entry;
}

// ===========================================================================
//  room/import
// ===========================================================================
void NRoomRouter::HandleImport(const std::string & method, json & in, json & out)
{
  NoteUi(in);
  if (method.find("POST") == std::string::npos) {
    out["result"] = "failure";
    out["error"]  = "Unsupported HTTP method for room/import";
    return;
  }

  const std::string id = RequestId(in);
  if (id.empty()) {
    out["result"] = "failure";
    out["error"]  = "Missing room id (send it in the body as {\"room\": \"<id>\"})";
    return;
  }

  // The config is a document holding the room (what room/backup answers for a single room), or one
  // entry of such a document. A document holding one room is taken as it is, whatever that room was
  // called where it came from, so someone else's export imports into a room of one's own. A document
  // holding several is read only for the room it names: guessing among many would import the wrong one.
  const json source = in.contains("config") ? NdmspcRoomMember(in, "config") : NdmspcRoomMember(in, "document");
  json       entry  = source;
  const json rooms  = NdmspcRoomMember(source, "rooms");

  // A config is not a document: it holds the analysis and nothing about a room, so it is turned into
  // the entry the rest of this works with. Both then take exactly the same path. What tells them apart
  // is that a config says `v` (how its format is versioned) where a document says `version`, and that a
  // document names rooms or carries a `snapshot` while a config does neither.
  if (source.is_object() && !rooms.is_array() && !source.contains("snapshot") &&
      (source.contains("v") || source.contains("steps") || source.contains("file") ||
       source.contains("view"))) {
    entry = NdmspcRoomConfigEntry(source);
  }

  if (source.is_object() && rooms.is_array()) {
    if (rooms.empty()) {
      out["result"] = "failure";
      out["code"]   = kBadConfig;
      out["error"]  = "The config holds no room";
      return;
    }
    if (rooms.size() == 1) {
      entry = rooms[0];
    }
    else {
      entry = json();
      for (const auto & candidate : rooms) {
        const json candidateId = NdmspcRoomMember(candidate, "room");
        if (candidate.is_object() && candidateId.is_string() &&
            candidateId.get<std::string>() == id) {
          entry = candidate;
          break;
        }
      }
      if (entry.is_null()) {
        out["result"] = "failure";
        out["code"]   = kBadConfig;
        out["error"]  = "The config holds " + std::to_string(rooms.size()) + " rooms and none is '" +
                        id + "'; a document with several rooms cannot say which one to import";
        return;
      }
    }
  }
  if (!entry.is_object() || entry.empty()) {
    out["result"] = "failure";
    out["code"]   = kBadConfig;
    out["error"]  = "Missing the room config (send a document from room/backup as \"config\")";
    return;
  }

  const NRequestIdentity identity = RequestIdentity(in);
  if (RefuseGuest(identity, out)) return;

  // Everything that can be refused is refused before anything is deleted: a config this deployment
  // cannot apply must never cost a room that works.
  //
  // The session has to be readable, or there is nothing to import.
  std::string sessionText;
  const json  stored = NdmspcRoomMember(entry, "snapshot");
  if (stored.is_object() && !stored.empty()) {
    sessionText = Ndmspc::NRoomSession::Encode(stored);
    json check;
    if (sessionText.empty() || !Ndmspc::NRoomSession::Decode(sessionText, check)) {
      out["result"] = "failure";
      out["code"]   = kBadConfig;
      out["error"]  = "The config's session cannot be read";
      return;
    }
  }

  json              skipped      = json::array();
  json              skeleton;
  std::string       skeletonError;
  const bool        haveSkeleton = Skeleton(skeleton, skeletonError);

  // The size: the request's, else the config's, else the skeleton's own default.
  const json        entryProfile = NdmspcRoomMember(entry, "profile");
  std::string       profile      = RequestProfile(in);
  if (profile.empty() && entryProfile.is_string()) profile = entryProfile.get<std::string>();
  if (haveSkeleton) {
    std::string       profileError;
    const std::string resolved = NRoomRouter::ProfileName(skeleton, profile, profileError);
    if (!profileError.empty()) {
      out["result"] = "failure";
      out["code"]   = kUnknownProfile;
      out["error"]  = profileError;
      return;
    }
    profile = resolved;
  }

  // The image: taken only when this deployment offers it, and rebuilt on this deployment's own image -
  // a config from elsewhere may pin a repository that does not exist here. A setting that cannot be
  // applied is reported rather than failing the import over it.
  const json        entryImage = NdmspcRoomMember(entry, "image");
  const std::string wantedImage =
      entryImage.is_string() ? entryImage.get<std::string>() : std::string();
  std::string image;
  if (!wantedImage.empty() && haveSkeleton) {
    const std::string base = NdmspcRoomImage(skeleton);
    if (!base.empty() && wantedImage == base) {
      image = base;
    }
    else {
      const std::string tag = NdmspcImageTag(wantedImage);
      for (const auto & choice : ImageTags(skeleton)) {
        const bool matches = !base.empty() && !tag.empty() && choice.is_string() &&
                             choice.get<std::string>() == tag;
        if (!matches) continue;
        image = NRoomRouter::WithTag(base, tag);
        break;
      }
    }
  }
  if (!wantedImage.empty() && image.empty()) {
    json skip;
    skip["setting"] = "image";
    skip["reason"]  = "this deployment does not offer '" + wantedImage + "'";
    skipped.push_back(std::move(skip));
  }

  Adopt();

  const NRoomRef ref = Resolve(id, identity);

  // Someone else's room is not this caller's to replace.
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(ref.name);
    if (it != fRooms.end() && !MaySee(it->second, identity)) {
      out["result"] = "failure";
      out["code"]   = kNotOwner;
      out["error"]  = NRoomRouter::NotOwnerMessage(ref.value, it->second.owner);
      return;
    }
  }

  // All or nothing: the room is deleted first, so what comes back is the config's room rather than a
  // mixture of the two. A room that is not tracked was never there, and this is simply its creation.
  CloseRoom(ref.value);

  // The session goes on the room before the room exists: the created Service carries it (see
  // EnsureWorker), so the room restores its whole combination tree as it comes up. Storing it only
  // afterwards is too late - a room asks for its session as it starts and gives up for good when told
  // there is none. The room is the caller's: the config's own owner and links are not carried, because
  // an import may come from somebody else's export.
  {
    std::lock_guard<std::mutex> lock(fMutex);
    NRoomState &                state = fRooms[ref.name];
    state.name                        = ref.name;
    state.value                       = ref.value;
    if (state.owner.empty() && !identity.Empty()) state.owner = identity.Owner();
    if (!sessionText.empty()) state.snapshot = sessionText;
  }

  json        payload;
  std::string error;
  std::string code;
  Outcome     ensured = Outcome::Failed;
  try {
    ensured = EnsureStart(ref.value, profile, image, /*wait=*/true, Replay::Stored, payload, error, code);
  }
  catch (const std::exception & e) {
    error   = std::string("cannot create the room: ") + e.what();
    code.clear();
    ensured = Outcome::Failed;
  }

  if (ensured != Outcome::Ready) {
    // A room the cluster cannot place keeps the session, so it comes back holding it when the
    // convergence path finishes the job (a room fetches its session as it wakes).
    if (ensured == Outcome::Pending && !sessionText.empty()) StoreSnapshot(ref.name, ref.value, sessionText);
    NLogError("[room] import of '%s' failed: %s", ref.value.c_str(), error.c_str());
    out["result"] = "failure";
    if (!code.empty()) out["code"] = code;
    out["error"] = error;
    return;
  }

  // The session came back through the room's own startup read; keeping it in the registry and on the
  // Service annotation is what a later scale-to-zero wakes up with.
  if (!sessionText.empty()) StoreSnapshot(ref.name, ref.value, sessionText);

  NLogInfo("[room] imported '%s'", ref.value.c_str());
  json done;
  done["room"]     = ref.value;
  done["name"]     = payload.value("name", ref.name);
  done["revision"] = payload.value("revision", std::string());
  done["session"]  = payload.value("session", std::string());
  if (!profile.empty()) done["profile"] = profile;
  if (!image.empty()) done["image"] = image;
  if (!skipped.empty()) done["skipped"] = skipped;

  // A watcher sees the room as the import left it now: the watch thread is woken to publish it.
  PublishNow();
  out["result"]  = "success";
  out["payload"] = done;
}

// ===========================================================================
//  room/config
// ===========================================================================
void NRoomRouter::HandleConfig(const std::string & method, json & in, json & out)
{
  NoteUi(in);
  if (method.find("GET") == std::string::npos && method.find("POST") == std::string::npos) {
    out["result"] = "failure";
    out["error"]  = "Unsupported HTTP method for room/config";
    return;
  }

  const std::string id = RequestId(in);
  if (id.empty()) {
    out["result"] = "failure";
    out["error"]  = "Missing room id (send it in the body as {\"room\": \"<id>\"})";
    return;
  }

  const NRequestIdentity identity = RequestIdentity(in);

  // What is exported is what the registry holds: adopt first, or a router that has just started
  // answers with an empty config for a room that is plainly there.
  Adopt();

  const NRoomRef ref = Resolve(id, identity);

  NRoomState room;
  {
    std::lock_guard<std::mutex> lock(fMutex);
    const auto                  it = fRooms.find(ref.name);
    if (it == fRooms.end()) {
      out["result"] = "failure";
      out["code"]   = kUnknownRoom;
      out["error"]  = "No room '" + id + "' is tracked here";
      return;
    }
    if (!MaySee(it->second, identity)) {
      out["result"] = "failure";
      out["code"]   = kNotOwner;
      out["error"]  = NRoomRouter::NotOwnerMessage(ref.value, it->second.owner);
      return;
    }
    room = it->second;
  }

  json snapshot;
  const bool hasSnapshot = Ndmspc::NRoomSession::Decode(Snapshot(room.name, room.value), snapshot);

  // The configuration, and nothing about the room: no id, no name, no owner, no links. What somebody
  // hands on is what they set up, not the room they set it up in.
  json config;
  config["v"] = 1;

  const json file = NdmspcRoomMember(snapshot, "file");
  if (hasSnapshot && file.is_string() && !file.get<std::string>().empty()) config["file"] = file;
  // The size it was created at, so an import can make a room the same size. A room that has none says
  // nothing rather than "": an absent size is the deployment's default, not a size called "".
  if (!room.profile.empty()) config["profile"] = room.profile;

  // The steps that were run, in the tools' own vocabulary. The router's own bookkeeping (`_identity`,
  // `_query`) is left out: it is about who asked, and a config is about what was done.
  json steps = json::array();
  for (const auto & action : NdmspcRoomMember(snapshot, "actions")) {
    if (!action.is_object()) continue;
    const json name = NdmspcRoomMember(action, "name");
    if (!name.is_string() || name.get<std::string>().empty()) continue;

    json step;
    step["action"] = name;
    json params    = NdmspcRoomMember(action, "in");
    if (params.is_object()) {
      for (auto it = params.begin(); it != params.end();) {
        if (it.key().empty() || it.key().front() == '_') it = params.erase(it);
        else ++it;
      }
      if (!params.empty()) step["params"] = params;
    }
    steps.push_back(std::move(step));
  }
  if (!steps.empty()) config["steps"] = steps;

  // And what was on screen: the sessions that were started, the pads and their tabs, and where the
  // drill-down was left. Each only when there is one - a config of a room nobody has done anything in
  // is just `{"v": 1}`.
  json view;
  const json sessions = NdmspcRoomMember(snapshot, "sessionNames");
  if (sessions.is_object() && !sessions.empty()) view["sessions"] = sessions;
  const json pads = NdmspcRoomMember(snapshot, "pads");
  if (pads.is_object() && !pads.empty()) view["pads"] = pads;
  const json point = NdmspcRoomMember(snapshot, "point");
  if (point.is_array() && !point.empty()) view["point"] = point;
  if (!view.empty()) config["view"] = view;

  NLogInfo("[room] exported the config of '%s'", room.value.c_str());
  out["result"]  = "success";
  out["payload"] = config;
}

// ===========================================================================
//  Usage statistics
// ===========================================================================

/// @brief The window a stats request asks for: body `range`, query `range`, or the last day.
static std::string NdmspcStatsRange(json & in)
{
  if (in.is_object()) {
    if (in.contains("range") && in["range"].is_string()) return in["range"].get<std::string>();
    if (in.contains("_query") && in["_query"].is_string()) {
      const auto params = NRoomRouter::ParseQuery(in["_query"].get<std::string>());
      const auto it     = params.find("range");
      if (it != params.end() && !it->second.empty()) return it->second;
    }
  }
  return "24h";
}

/// @brief Who a stats request asks about: "me" for the caller's own rows, else "all".
static std::string NdmspcStatsScope(json & in)
{
  std::string scope;
  if (in.is_object()) {
    if (in.contains("scope") && in["scope"].is_string()) scope = in["scope"].get<std::string>();
    else if (in.contains("_query") && in["_query"].is_string()) {
      const auto params = NRoomRouter::ParseQuery(in["_query"].get<std::string>());
      const auto it     = params.find("scope");
      if (it != params.end()) scope = it->second;
    }
  }
  std::string folded;
  for (char c : scope) folded.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  const auto first = folded.find_first_not_of(" \t");
  const auto last  = folded.find_last_not_of(" \t");
  folded = first == std::string::npos ? std::string() : folded.substr(first, last - first + 1);
  return (folded == "me" || folded == "self") ? "me" : "all";
}

/// @brief The person a stats request names: body `user`, or query `user` (admins only).
static std::string NdmspcStatsUser(json & in)
{
  std::string user;
  if (in.is_object()) {
    if (in.contains("user") && in["user"].is_string()) user = in["user"].get<std::string>();
    else if (in.contains("_query") && in["_query"].is_string()) {
      const auto params = NRoomRouter::ParseQuery(in["_query"].get<std::string>());
      const auto it     = params.find("user");
      if (it != params.end()) user = it->second;
    }
  }
  const auto first = user.find_first_not_of(" \t");
  if (first == std::string::npos) return {};
  const auto last = user.find_last_not_of(" \t");
  return user.substr(first, last - first + 1);
}

void NRoomRouter::HandleStatsSummary(const std::string & method, json & in, json & out)
{
  if (method.find("GET") == std::string::npos) {
    out["result"] = "failure";
    out["error"]  = "Unsupported HTTP method for ndmspc/stats/summary";
    return;
  }
  NoteUi(in);

  const std::string        scope = NdmspcStatsScope(in);
  const std::string        who   = NdmspcStatsUser(in);
  NRequestIdentity         identity;
  std::vector<std::string> only;
  std::string              named;
  if (scope == "me") {
    identity = RequestIdentity(in);
    if (identity.Empty()) {
      out["result"] = "failure";
      out["code"]   = "no_identity";
      out["error"]  = "Usage for yourself needs a name: sign in, or send 'owner'.";
      return;
    }
    only = identity.Identifiers();
  }
  else if (!who.empty()) {
    // A named person is an admin's question; everybody else may only ask about themselves.
    identity = RequestIdentity(in);
    if (!IsAdmin(identity)) {
      out["result"] = "failure";
      out["code"]   = "not_admin";
      out["error"]  = "Only a room admin (NDMSPC_ROOM_ADMINS) may read another person's usage.";
      return;
    }
    only  = {who};
    named = who;
  }

  json summary = fStats.Summary(NdmspcStatsRange(in), only);
  if (!summary.contains("rooms") || !summary["rooms"].is_object()) summary["rooms"] = json::object();
  if (!summary.contains("server") || !summary["server"].is_object()) summary["server"] = json::object();
  summary["scope"] = scope;
  if (!named.empty()) summary["user"] = named;

  size_t tracked = 0;
  {
    std::lock_guard<std::mutex> lock(fMutex);
    if (only.empty()) {
      tracked = fRooms.size();
    }
    else {
      for (const auto & entry : fRooms) {
        if (NRoomStats::MatchesAny(only, entry.second.owner)) ++tracked;
      }
    }
  }
  summary["rooms"]["tracked"] = static_cast<int>(tracked);
  summary["server"]["name"]   = "ndmspc-router";
  summary["server"]["version"] = NdmspcServerVersion();
  summary["server"]["public"]  = fStats.Public();

  out["result"]  = "success";
  out["payload"] = summary;
}

void NRoomRouter::HandleStatsUsers(const std::string & method, json & in, json & out)
{
  if (method.find("GET") == std::string::npos) {
    out["result"] = "failure";
    out["error"]  = "Unsupported HTTP method for ndmspc/stats/users";
    return;
  }
  // Three questions: everybody (admins), one named person (admins), or the caller's own row
  // (`scope=me`, anyone who can be identified). A client can never widen its own scope.
  const std::string        scope    = NdmspcStatsScope(in);
  const std::string        who      = NdmspcStatsUser(in);
  const NRequestIdentity   identity = RequestIdentity(in);
  std::vector<std::string> only;
  std::string              named;
  if (scope == "me") {
    if (identity.Empty()) {
      out["result"] = "failure";
      out["code"]   = "no_identity";
      out["error"]  = "Usage for yourself needs a name: sign in, or send 'owner'.";
      return;
    }
    only = identity.Identifiers();
  }
  else if (!who.empty()) {
    if (!IsAdmin(identity)) {
      out["result"] = "failure";
      out["code"]   = "not_admin";
      out["error"]  = "Only a room admin (NDMSPC_ROOM_ADMINS) may read another person's usage.";
      return;
    }
    only  = {who};
    named = who;
  }
  else if (!IsAdmin(identity)) {
    out["result"] = "failure";
    out["code"]   = "not_admin";
    out["error"]  = "Only a room admin (NDMSPC_ROOM_ADMINS) may read everyone's usage; ask for scope=me to read your own.";
    return;
  }

  json payload = fStats.Users(NdmspcStatsRange(in), only);
  payload["scope"] = scope;
  if (!named.empty()) payload["user"] = named;
  out["result"]    = "success";
  out["payload"]   = payload;
}

void NRoomRouter::HandleStatsExport(const std::string & method, json & in, json & out)
{
  if (method.find("GET") == std::string::npos) {
    out["result"] = "failure";
    out["error"]  = "Unsupported HTTP method for ndmspc/stats/export";
    return;
  }
  const NRequestIdentity identity = RequestIdentity(in);
  if (!IsAdmin(identity)) {
    out["result"] = "failure";
    out["code"]   = "not_admin";
    out["error"]  = "Only a room admin (NDMSPC_ROOM_ADMINS) may export the raw usage records.";
    return;
  }

  std::string family = in.is_object() ? in.value("type", std::string()) : std::string();
  if (family.empty() && in.is_object()) family = in.value("family", std::string());
  if (family != "rooms" && family != "users") family = "users";

  const std::string range = NdmspcStatsRange(in);
  const std::string csv   = fStats.Export(range, family);
  out["result"]              = "success";
  out["payload"]["type"]     = family;
  out["payload"]["range"]    = range;
  out["payload"]["csv"]      = csv;
}

void NRoomRouter::HandleStatsPresence(const std::string & method, json & in, json & out)
{
  if (method.find("POST") == std::string::npos) {
    out["result"] = "failure";
    out["error"]  = "Unsupported HTTP method for ndmspc/stats/presence";
    return;
  }

  const NRequestIdentity identity = RequestIdentity(in);
  std::string            user     = identity.Owner();
  if (user.empty()) user = NRoomRouter::RequestOwner(in);
  if (user.empty()) {
    out["result"] = "failure";
    out["error"]  = "A presence report needs a user (sign in, or send 'owner').";
    return;
  }

  const std::string role    = IsAdmin(identity) ? "admin" : (GuestCaller(identity) ? "guest" : "owner");
  const std::string state   = in.value("state", std::string("visible"));
  std::string       instance = in.value("instance", std::string());
  if (instance.empty()) instance = in.value("session", std::string());
  if (instance.empty()) {
    out["result"] = "failure";
    out["error"]  = "A presence report needs an 'instance' (one id per UI tab).";
    return;
  }

  const bool recorded = fStats.Presence(user, role, instance, state, in.value("client", std::string("ndmspc-ui")),
                                        in.value("client_version", std::string()));
  out["result"]            = "success";
  out["payload"]["user"]   = user;
  out["payload"]["state"]  = state;
  out["payload"]["recorded"] = recorded;
}

} // namespace Ndmspc

