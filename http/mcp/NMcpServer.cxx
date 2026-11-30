#include "NMcpServer.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <utility>

#include <THttpCallArg.h>
#include <TROOT.h>
#include <TSystem.h>

#include "ndmspc/core/NUtils.h"
#include "ndmspc/http/NHttpServer.h"
#include "ndmspc/http/NInstanceTree.h"
#include "ndmspc/ndmspc.h"

namespace Ndmspc {
namespace {

/// @brief The action's own name: the last segment of a handler key (`ndmspc/ngnt/open` -> `open`).
///
/// The workspace keys a schema by the action alone - "what this group calls it" - so the split is on the
/// **last** slash: a key carries its namespace and group before that (`ndmspc/ngnt/open`), and splitting
/// on the first one would look for a workspace entry called `ngnt/open` and find nothing.
std::string ShortKey(const std::string & handlerKey)
{
  const auto pos = handlerKey.rfind('/');
  return pos == std::string::npos ? handlerKey : handlerKey.substr(pos + 1);
}

json ResultResponse(const json & id, const json & result)
{
  json response;
  response["jsonrpc"] = "2.0";
  response["id"]      = id;
  response["result"]  = result;
  return response;
}

json ErrorResponse(const json & id, int code, const std::string & message)
{
  json response;
  response["jsonrpc"]     = "2.0";
  response["id"]          = id;
  response["error"]["code"]    = code;
  response["error"]["message"] = message;
  return response;
}

/// @brief The HTTP verb a tool call uses when the caller names none: the one the tool advertises.
///
/// The tool's `inputSchema` says which verb its `method` defaults to (GET for a read-only action
/// such as `state`). Sending POST regardless would make a read-only action take a write path.
std::string DefaultMethodFor(const NMcpToolInfo * info)
{
  if (info != nullptr && !info->methods.empty()) {
    const bool hasPost = std::find(info->methods.begin(), info->methods.end(), "POST") != info->methods.end();
    return hasPost ? "POST" : info->methods.front();
  }
  return "POST";
}

} // namespace

NMcpServer::NMcpServer(NHttpServer * server) : NMcpServer(server, Options{}) {}

NMcpServer::NMcpServer(NHttpServer * server, Options opts) : fServer(server), fOpts(std::move(opts))
{
  if (fOpts.serverVersion.empty()) {
    fOpts.serverVersion = std::string(NDMSPC_VERSION) + "-" + NDMSPC_VERSION_RELEASE;
  }
}

std::string NMcpServer::ToolName(const std::string & handlerKey)
{
  std::string name;
  name.reserve(handlerKey.size());
  bool previousUnderscore = false;
  for (char c : handlerKey) {
    const unsigned char uc = static_cast<unsigned char>(c);
    const bool          plain = (uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') || (uc >= '0' && uc <= '9');
    if (plain || c == '_' || c == '-') {
      name.push_back(c);
      previousUnderscore = false;
    }
    else if (!previousUnderscore) {
      name.push_back('_');
      previousUnderscore = true;
    }
  }
  if (name.size() > 64) name.resize(64);
  return name;
}

const NMcpToolInfo * NMcpServer::LookupToolInfo(const std::string & handlerKey) const
{
  if (gNdmspcMcpTools == nullptr) return nullptr;
  const auto it = gNdmspcMcpTools->find(handlerKey);
  return it != gNdmspcMcpTools->end() ? &it->second : nullptr;
}

bool NMcpServer::IsExcluded(const std::string & handlerKey) const
{
  const NMcpToolInfo * info = LookupToolInfo(handlerKey);
  if (info != nullptr && info->hidden) return true;
  if (std::find(fOpts.excludeActions.begin(), fOpts.excludeActions.end(), handlerKey) != fOpts.excludeActions.end()) {
    return true;
  }
  if (!fOpts.toolPrefixes.empty()) {
    for (const auto & prefix : fOpts.toolPrefixes) {
      if (handlerKey == prefix || handlerKey.rfind(prefix + "/", 0) == 0) return false;
    }
    return true;
  }
  return false;
}

std::string NMcpServer::Describe(const std::string & handlerKey) const
{
  const NMcpToolInfo * info = LookupToolInfo(handlerKey);
  if (info != nullptr && !info->description.empty()) return info->description;
  return "NGnTree action '" + handlerKey + "'.";
}

std::string NMcpServer::FindHandlerKey(const std::string & toolName) const
{
  if (!fServer) return {};
  const auto handlers = fServer->GetHttpHandlers();
  for (const auto & [key, fn] : handlers) {
    (void)fn;
    if (IsExcluded(key)) continue;
    if (ToolName(key) == toolName) return key;
  }
  return {};
}

json NMcpServer::BuildTools() const
{
  json tools = json::array();
  if (!fServer) return json{{"tools", tools}};

  // Deferred tools are served from the build-time catalog when one exists (see
  // `--write-tool-catalog`): `tools/list` is asked when a room opens, and loading every macro there
  // is what made an open pay for every tool. A macro still loads the first time one of its actions
  // is called (the action resolver), or when a client asks for it on purpose (`ndmspc/warmup`).
  // With no catalog - a checkout, a macro being edited - the loader loads only the deferred macros
  // that declare no tool group: a tool that names its actions is published from its placeholder, so
  // its macro stays out of memory until it is selected, while a macro with nothing declared has to
  // be run to be described at all. `make.sh install` writes the catalog, which is what makes the
  // first listing complete without running anything.
  json        catalog = json::array();
  bool        haveCatalog = false;
  std::string catalogPath;
  if (const char * env = gSystem->Getenv("NDMSPC_TOOL_CATALOG")) catalogPath = env;
  const bool  forceEager = catalogPath == "none" || catalogPath == "off" || catalogPath == "0";
  if (forceEager) catalogPath.clear();
  if (catalogPath.empty() && !forceEager) {
    // Generated state, so it lives in the user directory beside the compiled libraries - not in the
    // data root, which an installation may not let the server write and which holds what it ships.
    catalogPath = NUtils::ToolCacheDir() + "/tools.catalog.json";
  }
  if (!catalogPath.empty()) {
    std::ifstream in(catalogPath);
    if (in) {
      try {
        const json document = json::parse(in);
        if (document.is_array()) {
          catalog     = document;
          haveCatalog = true;
        }
        else if (document.is_object() && document.contains("tools") && document["tools"].is_array()) {
          catalog     = document["tools"];
          haveCatalog = true;
        }
      }
      catch (const std::exception &) {
        haveCatalog = false; // a broken catalog is no catalog: fall back to loading
      }
    }
  }
  static std::once_flag catalogLogged;
  if (haveCatalog) {
    std::call_once(catalogLogged, [&]() {
      NLogInfo("tool catalog: serving deferred tools from '%s'", catalogPath.c_str());
    });
  }
  else if (gNdmspcToolLoader != nullptr) {
    std::call_once(catalogLogged, []() {
      NLogInfo("tool catalog: none, loading the macros that declare no tool group");
    });
    gNdmspcToolLoader();
  }

  // A client that has just connected lists the tools so it can show them, and the room is already on a
  // group by then - so load that group's macro here as well, exactly as picking it would. Without
  // this the tool the room says it is looking at is the one still waiting to be compiled, and it
  // loads only on its first Run. The group is the room's own (`state.group`), which the bootstrap
  // derives when a client never picked one.
  if (gNdmspcGroupLoader != nullptr) {
    const std::string group = fServer->CurrentGroup();
    if (!group.empty()) gNdmspcGroupLoader(group);
  }
  std::map<std::string, json> catalogByName;
  for (const auto & tool : catalog) {
    if (tool.is_object()) catalogByName[tool.value("name", "")] = tool;
  }

  json inspectorProperties = json::object();
  try {
    const json schema = fServer->GetInspectorSchema();
    if (schema.contains("inspector") && schema["inspector"].is_object() &&
        schema["inspector"].contains("properties") && schema["inspector"]["properties"].is_object()) {
      inspectorProperties = schema["inspector"]["properties"];
    }
  }
  catch (const std::exception &) {
  }

  std::set<std::string> usedNames;
  std::vector<std::string> keys;
  {
    const auto handlers = fServer->GetHttpHandlers();
    for (const auto & [key, fn] : handlers) {
      (void)fn;
      if (IsExcluded(key)) continue;

      const std::string toolName = ToolName(key);
      if (toolName.empty()) continue;
      if (!usedNames.insert(toolName).second) continue; // skip name collisions

      keys.push_back(key);
    }
  }

  // The workspace is the authority on a field's *data*: the options that exist right now (a binning's
  // name, a parameter's name), an array's element type, the select/multiselect/tree hint, the nested
  // tree a `format:"tree"` field picks from, and the current default. A macro declares what a field
  // *is* — its type and its description — which is all it can know at load time. Merging whole
  // properties threw the data away: it is how a binning name became a plain text box and a parameter
  // list lost its options.
  const auto isDataKeyword = [](const std::string & keyword) {
    return keyword == "enum" || keyword == "items" || keyword == "format" || keyword == "default" ||
           keyword == "nodes";
  };

  for (const auto & key : OrderByDependency(keys)) {
    const std::string toolName = ToolName(key);
    const std::string shortKey = ShortKey(key);

    const NMcpToolInfo * info = LookupToolInfo(key);

    // The live schema of a tool is the one **its own group** published. The flat view keeps only the last
    // writer and every group has an `open`, so reading it handed `ngnt/open` the ML connection's fields
    // (url, certificate, passphrase) — the form looked like a connection dialog with a `file` on top.
    const std::string group = key.rfind('/') == std::string::npos ? std::string() : key.substr(0, key.rfind('/'));

    json         inputSchema = json::object();
    const auto & byGroup     = fServer->GetWorkspaceByGroup();
    const auto   groupSchema = group.empty() ? byGroup.end() : byGroup.find(group);
    if (groupSchema != byGroup.end() && groupSchema->second.is_object() &&
        groupSchema->second.contains(shortKey) && groupSchema->second[shortKey].is_object()) {
      inputSchema = groupSchema->second[shortKey];
    }
    else if (byGroup.empty() && inspectorProperties.contains(shortKey) && inspectorProperties[shortKey].is_object()) {
      // Nothing has been published per group yet — a fresh room, or a unit test that seeds only the flat
      // view — so the flat entry is all there is and it can only be this tool's.
      //
      // Once *any* group has published, the flat view is off limits here: it keeps only the last writer,
      // and every group has an `open`, so reading it handed `ndmspc/ml/open` the `file` field of an
      // `ndmspc/ngnt/open` that had run earlier (the ML form showed a filename it never declares). A group
      // that has not published yet starts from its own declaration instead, which is the truth.
      inputSchema = inspectorProperties[shortKey];
    }
    if (!inputSchema.contains("type") || inputSchema["type"].is_null()) inputSchema["type"] = "object";
    if (!inputSchema.contains("properties") || !inputSchema["properties"].is_object()) {
      inputSchema["properties"] = json::object();
    }

    // Merge any extra schema declared by the macro (properties are merged per key).
    if (info != nullptr && info->inputSchema.is_object()) {
      for (auto it = info->inputSchema.begin(); it != info->inputSchema.end(); ++it) {
        if (it.key() == "properties" && it.value().is_object()) {
          for (auto prop = it.value().begin(); prop != it.value().end(); ++prop) {
            json & target = inputSchema["properties"][prop.key()];
            if (!prop.value().is_object()) {
              target = prop.value();
              continue;
            }
            for (auto field = prop.value().begin(); field != prop.value().end(); ++field) {
              // The live workspace is the authority on the data a field *offers* — the enum, items,
              // format or nodes that exist right now — but not on a `default` the macro declares: a
              // fresh form starts on the tool's own default, not on whatever was used last. (The live
              // one still fills a field the macro leaves open, which is below.)
              const std::string & keyword = field.key();
              if (keyword != "default" && target.contains(keyword) && isDataKeyword(keyword)) continue;
              target[keyword] = field.value();
            }
          }
        }
        else {
          inputSchema[it.key()] = it.value();
        }
      }
    }

    // Accept arguments that are not declared here. The inspector schema is populated
    // lazily (built from the workspace on first use), so before an action has run its
    // properties are unknown; without this, clients that validate arguments against the
    // schema drop every undeclared parameter (e.g. 'file' for ndmspc/ngnt/open). A macro may
    // still set additionalProperties explicitly to tighten its tool.
    if (!inputSchema.contains("additionalProperties")) inputSchema["additionalProperties"] = true;

    if (fOpts.exposeMethodParam) {
      json method;
      method["type"]        = "string";
      method["description"] = "HTTP verb for this action (default: POST).";
      if (info != nullptr && !info->methods.empty()) {
        method["enum"]     = info->methods;
        const bool hasPost = std::find(info->methods.begin(), info->methods.end(), "POST") != info->methods.end();
        method["default"]  = hasPost ? "POST" : info->methods.front();
      }
      else {
        method["enum"]    = {"GET", "POST", "PATCH", "DELETE"};
        method["default"] = "POST";
      }
      inputSchema["properties"]["method"] = method;
    }

    json tool;
    tool["name"] = toolName;
    if (info != nullptr && !info->title.empty()) tool["title"] = info->title;
    tool["description"] = Describe(key);
    tool["inputSchema"] = inputSchema;
    // Publish the tool's prerequisites: MCP reserves `_meta` for extensions, and a
    // domain-prefixed key is the shape the spec asks for. The position in `tools` already
    // carries the order; this says what has to have run first.
    if (info != nullptr && !info->dependsOn.empty()) {
      tool["_meta"]["ndmspc.io/dependsOn"] = info->dependsOn;
    }
    // And whether the action starts a combination on its own: a group whose actions declare no
    // dependency is otherwise plain tools with no tree, and a single-action tool could never be a step.
    // Saying `root` makes the group a combination whose first step is this action.
    if (info != nullptr && info->root) {
      tool["_meta"]["ndmspc.io/root"] = true;
    }
    // And whether the step has a Run at all: a step that works through its own form says so here, so the
    // client can leave the button out without knowing which actions those are.
    if (info != nullptr && !info->runButton) {
      tool["_meta"]["ndmspc.io/run"] = false;
    }
    // And the tool's own guided tours, when it declares any: what each is called, what it does, and the
    // combination of steps the client walks. Declared here rather than invented by the client, so the
    // tool says what a tour of it should do — and a tool with no tour simply declares none. A tool may
    // declare **several** (`tutorial` an array — a browsing tour, then a projecting one); one alone is
    // published under the key clients have always read.
    if (info != nullptr) {
      if (info->tutorial.is_array()) {
        json tours = json::array();
        for (const auto & one : info->tutorial) {
          if (one.is_object() && one.contains("steps") && one["steps"].is_array() &&
              !one["steps"].empty()) {
            tours.push_back(one);
          }
        }
        if (!tours.empty()) tool["_meta"]["ndmspc.io/tutorials"] = tours;
      }
      else if (info->tutorial.is_object() && info->tutorial.contains("steps") &&
               info->tutorial["steps"].is_array() && !info->tutorial["steps"].empty()) {
        tool["_meta"]["ndmspc.io/tutorial"] = info->tutorial;
      }
    }
    // What a client needs to name the group in words, to group the tools, to call the tool by its own key
    // (the MCP name flattens `/` to `_`, which cannot be undone when the key has a subgroup), and to find
    // a platform control tool by role rather than by a name it would otherwise have to know.
    if (info != nullptr) {
      // The group is published for every tool, and it is a key's own (`ndmspc/browser` for
      // `ndmspc/browser/open`) - which the tool name spells `ndmspc_browser`. A client left to guess from
      // the name would ask for the session of a group the server does not have.
      const std::string group = Ndmspc::NInstanceTree::GroupOf(key);
      if (!group.empty()) tool["_meta"]["ndmspc.io/group"] = group;
      if (!info->groupLabel.empty()) tool["_meta"]["ndmspc.io/groupLabel"] = info->groupLabel;
      if (!info->action.empty()) tool["_meta"]["ndmspc.io/action"] = info->action;
      if (!info->control.empty()) tool["_meta"]["ndmspc.io/control"] = info->control;
      // And whether a client should offer it at all: a tool that is only called on the room's behalf is
      // published like any other, and this says not to list it for browsing.
      if (!info->explorer) tool["_meta"]["ndmspc.io/explorer"] = false;
    }
    // A deferred tool's entry action is registered as a placeholder (`LazyToolEntry`) so the group
    // is visible before the macro loads. That placeholder knows nothing about the tool - no metadata,
    // only the generic `method` argument. When the catalog knows this name, its entry is the tool's
    // own description, group and schema, so it is published instead.
    if (info == nullptr) {
      const auto fromCatalog = catalogByName.find(toolName);
      if (fromCatalog != catalogByName.end()) {
        tools.push_back(fromCatalog->second);
        continue;
      }
    }
    tools.push_back(tool);
  }

  // A deferred tool the catalog knows is published with what it declared at build time. A name that
  // is also loaded keeps the loaded entry, whose schema is the live one.
  for (const auto & tool : catalog) {
    if (!tool.is_object()) continue;
    const std::string name = tool.value("name", "");
    if (name.empty() || !usedNames.insert(name).second) continue;
    tools.push_back(tool);
  }

  return json{{"tools", tools}};
}

std::vector<std::string> NMcpServer::OrderByDependency(const std::vector<std::string> & keys) const
{
  const std::set<std::string> present(keys.begin(), keys.end());

  // Tie-break: lower `order` first, then the handler key, so tools that declare neither keep the
  // alphabetical order they had before dependencies existed.
  std::map<std::string, int> orderOf;
  for (const auto & key : keys) {
    const NMcpToolInfo * info = LookupToolInfo(key);
    orderOf[key]              = info != nullptr ? info->order : 0;
  }
  const auto rank = [&orderOf](const std::string & key) { return std::make_pair(orderOf.at(key), key); };

  std::map<std::string, std::vector<std::string>> dependents;
  std::map<std::string, int>                      indegree;
  for (const auto & key : keys) {
    indegree[key] = 0;
  }
  for (const auto & key : keys) {
    const NMcpToolInfo * info = LookupToolInfo(key);
    if (info == nullptr) continue;
    for (const auto & dep : info->dependsOn) {
      // Only a prerequisite that is actually listed here can gate this tool; one naming an
      // unregistered action (another macro's) is ignored.
      if (dep == key || present.find(dep) == present.end()) continue;
      if (std::find(dependents[dep].begin(), dependents[dep].end(), key) != dependents[dep].end()) continue;
      dependents[dep].push_back(key);
      indegree[key]++;
    }
  }

  // Kahn's algorithm, the ready set kept ordered by the tie-break above.
  std::set<std::pair<int, std::string>> ready;
  for (const auto & key : keys) {
    if (indegree[key] == 0) ready.insert(rank(key));
  }

  std::vector<std::string> ordered;
  ordered.reserve(keys.size());
  while (!ready.empty()) {
    const auto        it  = ready.begin();
    const std::string key = it->second;
    ready.erase(it);
    ordered.push_back(key);
    for (const auto & dependent : dependents[key]) {
      if (--indegree[dependent] == 0) ready.insert(rank(dependent));
    }
  }

  if (ordered.size() != keys.size()) {
    // A cycle (a mis-declared dependency): keep every tool, appending the ones that could not be
    // ordered, so a bad declaration never hides a tool.
    NLogWarning("Tool dependency cycle: %zu of %zu actions could not be ordered by dependency",
                keys.size() - ordered.size(), keys.size());
    std::set<std::string> emitted(ordered.begin(), ordered.end());
    std::vector<std::string> rest;
    for (const auto & key : keys) {
      if (emitted.find(key) == emitted.end()) rest.push_back(key);
    }
    std::sort(rest.begin(), rest.end(), [&rank](const std::string & a, const std::string & b) {
      return rank(a) < rank(b);
    });
    ordered.insert(ordered.end(), rest.begin(), rest.end());
  }

  return ordered;
}

json NMcpServer::CallTool(const std::string & toolName, const json & arguments) const
{
  json content = json::array();

  const std::string handlerKey = FindHandlerKey(toolName);
  if (!fServer || handlerKey.empty()) {
    content.push_back({{"type", "text"}, {"text", "Unknown tool: " + toolName}});
    return json{{"content", content}, {"isError", true}};
  }

  json in = arguments.is_object() ? arguments : json::object();
  // Default to the verb the tool advertises (its schema default) rather than always POST, so a
  // read-only tool such as `state` is not sent a write verb it would answer differently.
  std::string method = DefaultMethodFor(LookupToolInfo(handlerKey));
  if (in.contains("method") && in["method"].is_string()) {
    method = in["method"].get<std::string>();
    in.erase("method");
  }

  auto arg = std::make_shared<THttpCallArg>();
  arg->SetMethod(method.c_str());
  arg->SetPathName("api");
  arg->SetFileName(handlerKey.c_str());
  if (!in.empty()) arg->SetPostData(in.dump());

  // Run as the caller that reached this endpoint: the synthetic request below is built from the
  // tool's arguments alone, so nothing else would say who asked (see SetCallerIdentity).
  fServer->ProcessRequestAs(arg, fCallerIdentity);

  std::string text;
  if (arg->GetContent() != nullptr && arg->GetContentLength() > 0) {
    text.assign(static_cast<const char *>(arg->GetContent()), arg->GetContentLength());
  }

  bool isError    = false;
  json structured = nullptr;
  if (!text.empty()) {
    try {
      structured = json::parse(text);
      if (structured.is_object() && structured.contains("error") && !structured["error"].is_null()) isError = true;
    }
    catch (const json::parse_error &) {
      structured = nullptr;
    }
  }

  content.push_back({{"type", "text"}, {"text", text}});
  json result;
  result["content"] = content;
  if (!structured.is_null()) result["structuredContent"] = structured;
  result["isError"] = isError;
  return result;
}

json NMcpServer::Handle(const json & message) const
{
  if (!message.is_object()) return ErrorResponse(nullptr, -32600, "Invalid Request");

  const bool hasId = message.contains("id") && !message["id"].is_null();
  const json id    = hasId ? message["id"] : json(nullptr);

  if (!message.contains("method") || !message["method"].is_string()) {
    return hasId ? ErrorResponse(id, -32600, "Invalid Request") : json(nullptr);
  }

  const std::string method = message["method"].get<std::string>();
  const json        params = message.contains("params") && message["params"].is_object() ? message["params"] : json::object();

  // Notifications carry no id and never produce a response.
  if (!hasId) return json(nullptr);

  if (method == "initialize") {
    json result;
    result["protocolVersion"] = fOpts.protocolVersion;
    if (params.contains("protocolVersion") && params["protocolVersion"].is_string()) {
      result["protocolVersion"] = params["protocolVersion"].get<std::string>();
    }
    result["capabilities"]["tools"]["listChanged"] = false;
    result["serverInfo"]["name"]                   = fOpts.serverName;
    result["serverInfo"]["version"]                = fOpts.serverVersion;
    return ResultResponse(id, result);
  }

  if (method == "ping") return ResultResponse(id, json::object());

  if (method == "tools/list") return ResultResponse(id, BuildTools());

  if (method == "tools/call") {
    if (!params.contains("name") || !params["name"].is_string()) {
      return ErrorResponse(id, -32602, "Invalid params: 'name' is required");
    }
    const std::string toolName = params["name"].get<std::string>();
    if (FindHandlerKey(toolName).empty()) {
      return ErrorResponse(id, -32602, "Unknown tool: " + toolName);
    }
    const json arguments = params.contains("arguments") && params["arguments"].is_object() ? params["arguments"]
                                                                                           : json::object();
    return ResultResponse(id, CallTool(toolName, arguments));
  }

  return ErrorResponse(id, -32601, "Method not found: " + method);
}

json NMcpServer::HandleText(const std::string & text) const
{
  json message;
  try {
    message = json::parse(text);
  }
  catch (const json::parse_error &) {
    return ErrorResponse(nullptr, -32700, "Parse error");
  }
  return Handle(message);
}

} // namespace Ndmspc
