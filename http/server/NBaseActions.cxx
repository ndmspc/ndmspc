// The server's own base actions (health, state), as framework code.
//
// NBaseActions.h says what they are and why they are not a macro; this file is their
// implementation. The two handlers are lifted from the toolBase.C macro they replace, and their
// lambdas stay non-capturing so they convert to the NHttpFuncPtr the handler map holds.

#include "NBaseActions.h"

#include <chrono>
#include <map>
#include <string>
#include <vector>

#include "ndmspc/core/NLogger.h"
#include "ndmspc/http/NHttpServer.h"
#include "ndmspc/http/NInstanceTree.h"
#include "ndmspc/http/NMacroBuilder.h"

namespace Ndmspc {

bool RegisterBaseActions()
{
  if (gNdmspcHttpHandlers == nullptr) return false;

  auto & handlers = *(gNdmspcHttpHandlers);

  // MCP tool metadata (see toolNgnt.C for the convention)
  Ndmspc::RegisterMcpTool("ndmspc/health", {
      .description = "Server health and workspace snapshot (GET prints the server, POST/PATCH return the workspace).",
      .methods     = {"GET", "POST", "PATCH", "DELETE"},
      .control     = "health",
      .explorer    = false, // a platform control: the room's own chrome drives it, no tool to offer
  });
  Ndmspc::RegisterMcpTool("ndmspc/heartbeat", {
      .description = "The server's heartbeat interval: GET reports it, POST sets it (milliseconds), so "
                     "a view can ask for finer readings while something long is running and put the "
                     "deployment's own back afterwards.",
      .methods     = {"GET", "POST"},
      .inputSchema = {{"properties", {{"intervalMs", {{"type", "integer"}}}}}},
      .control     = "heartbeat",
      .explorer    = false, // a platform control: the room's own chrome drives it, no tool to offer
  });
  Ndmspc::RegisterMcpTool("ndmspc/state", {
      .description = "Inspect or reset server state: GET returns the workspace inspector schema, PATCH updates "
                     "the heartbeat, DELETE resets the server.",
      .methods     = {"GET", "PATCH", "DELETE"},
      .control     = "state",
      .explorer    = false, // a platform control: the room's own chrome drives it, no tool to offer
  });
  Ndmspc::RegisterMcpTool("ndmspc/group", {
      .description = "The tool group the room is looking at: GET reports it, PATCH sets it for every client.",
      .methods     = {"GET", "PATCH", "POST"},
      .control     = "group",
      .explorer    = false, // a platform control: the room's own chrome drives it, no tool to offer
  });
  Ndmspc::RegisterMcpTool("ndmspc/reload", {
      .description = "Tell every client of this room to reload: what the room router says after it has "
                     "rolled the room onto another image, so the viewers move to the new revision instead "
                     "of sitting on one that is about to go away. Broadcast to every connection, and "
                     "best-effort - a room that is already gone cannot be told.",
      .methods     = {"POST"},
      .inputSchema = {{"properties",
                       {{"image",
                         {{"type", "string"},
                          {"description", "The image the room is being replaced with (for the message)."}}}}}},
      .control     = "reload",
      .explorer    = false, // a platform control: the router drives it, no tool to offer
  });
  Ndmspc::RegisterMcpTool("ndmspc/pads", {
      .description = "What the room has drawn: GET reports the pads it keeps per session, DELETE forgets "
                     "them so a view that joins afterwards starts empty. A view's own Clear all empties "
                     "what it is shown; without this the room would hand the drawings back.",
      .methods     = {"GET", "DELETE"},
      .inputSchema = {{"properties",
                       {{"group", {{"type", "string"}, {"description", "The tool group whose pads go."}}},
                        {"session", {{"type", "string"}, {"description", "The session whose pads go; over the group."}}}}}},
      .control     = "pads",
      .explorer    = false, // a platform control: the room's own chrome drives it, no tool to offer
  });
  Ndmspc::RegisterMcpTool("ndmspc/empty", {
      .description = "Empty the room in place: every session and its drawings go, leaving a fresh empty "
                     "room while the connection stays. The lighter half of `ndmspc/state` DELETE: the "
                     "process, its sockets and the tool group's own defaults are kept.",
      .methods     = {"DELETE"},
      .control     = "empty",
      .explorer    = false, // a platform control: the room's own chrome drives it, no tool to offer
  });

  handlers["ndmspc/health"] = [](std::string method, json & /*httpIn*/, json & httpOut, json & wsOut,
                          std::map<std::string, TObject *> &) {
    auto server = Ndmspc::gNHttpServer;

    if (method.find("GET") != std::string::npos) {
      server->Print();
      httpOut["result"] = "success";
    }
    else if (method.find("POST") != std::string::npos) {
      // wsOut["workspace"] = server->GetWorkspace();
      wsOut["payload"]["workspace"] = server->GetWorkspace();
      // wsOut["health"] = "ok";
      // server->WebSocketBroadcast(wsOut);
      httpOut["result"] = "success";
    }
    else if (method.find("PATCH") != std::string::npos) {
      wsOut["payload"]["workspace"] = server->GetWorkspace();
      httpOut["result"] = "success";
    }

    else if (method.find("DELETE") != std::string::npos) {
      httpOut["result"] = "success";
    }
    else {
      httpOut["error"] = "Unsupported HTTP method for test action";
    }
  };

  handlers["ndmspc/heartbeat"] = [](std::string method, json & httpIn, json & httpOut, json & /*wsOut*/,
                             std::map<std::string, TObject *> &) {
    auto server = Ndmspc::gNHttpServer;
    if (server == nullptr) {
      httpOut["result"] = "failure";
      httpOut["error"]  = "No server to set the heartbeat on";
      return;
    }

    if (method.find("POST") != std::string::npos) {
      const int wanted  = httpIn.value("intervalMs", 0);
      int       interval = wanted;
      // Clamped at both ends: under the floor the readings are noise and the socket spins, and over the
      // deployment's own interval a room would stop reporting as often as it does by default.
      const int ceiling = server->GetHeartbeatDefaultMs();
      if (interval < 250) interval = 250;
      if (interval > ceiling) interval = ceiling;
      server->SetHeartbeatMs(interval);
    }
    else if (method.find("GET") == std::string::npos) {
      httpOut["result"] = "failure";
      httpOut["error"]  = "Unsupported HTTP method for heartbeat";
      return;
    }

    httpOut["result"]                        = "success";
    httpOut["payload"]["intervalMs"]         = server->GetHeartbeatMs();
    httpOut["payload"]["defaultIntervalMs"]  = server->GetHeartbeatDefaultMs();
  };

  handlers["ndmspc/reload"] = [](std::string method, json & httpIn, json & httpOut, json & wsOut,
                           std::map<std::string, TObject *> &) {
    if (method.find("POST") == std::string::npos) {
      httpOut["result"] = "failure";
      httpOut["error"]  = "Unsupported HTTP method for reload";
      return;
    }

    // What is broadcast comes from `wsOut`: the server sends the payload to every connection of this room
    // once the handler returns (the same path a drawing takes, and the pads record). Every client reads it
    // and reloads, which is what moves them onto the revision that replaced this one.
    wsOut["payload"]["state"]["reload"] = httpIn.value("image", std::string());
    httpOut["result"]                   = "success";
  };

  handlers["ndmspc/pads"] = [](std::string method, json & httpIn, json & httpOut, json & wsOut,
                         std::map<std::string, TObject *> &) {
    auto server = Ndmspc::gNHttpServer;
    if (server == nullptr) {
      httpOut["result"] = "failure";
      httpOut["error"]  = "No server to forget the pads on";
      return;
    }

    if (method.find("DELETE") != std::string::npos) {
      // The session's drawings go, and its group's with them: a view that named no session files under the
      // group, so forgetting one without the other would leave what was drawn before the session existed.
      const std::string group   = httpIn.value("group", "");
      const std::string session = httpIn.value("session", "");
      if (session.empty() && group.empty()) {
        server->ForgetPads("");
      }
      else {
        if (!session.empty()) server->ForgetPads(session);
        if (!group.empty()) server->ForgetPads(group);
      }
      // One view's Clear all empties the room's pads, so every other view follows rather than keeping what
      // the room no longer holds.
      wsOut["payload"]["pads"] = server->GetPads();
    }
    else if (method.find("GET") == std::string::npos) {
      httpOut["result"] = "failure";
      httpOut["error"]  = "Unsupported HTTP method for pads";
      return;
    }

    httpOut["result"]          = "success";
    httpOut["payload"]["pads"] = server->GetPads();
  };

  handlers["ndmspc/empty"] = [](std::string method, json & /*httpIn*/, json & httpOut, json & wsOut,
                                std::map<std::string, TObject *> & /*inputs*/) {
    auto server = Ndmspc::gNHttpServer;
    if (server == nullptr) {
      httpOut["result"] = "failure";
      httpOut["error"]  = "No server to empty";
      return;
    }
    if (method.find("DELETE") == std::string::npos) {
      httpOut["result"] = "failure";
      httpOut["error"]  = "Unsupported HTTP method for empty";
      return;
    }
    server->ClearSessions();
    // Every other viewer is still showing what the room just forgot: send the whole empty room with the
    // answer. A DELETE on a node route posts `combinations`/`session`/`sessions` itself (see
    // NHttpServer::ProcessRequest), but this action has no node, so it must state them here - without
    // the session list a client keeps showing the session it had and points at nodes that are gone.
    const json sessions                = server->SessionList();
    wsOut["payload"]["combinations"]   = Ndmspc::NInstanceTree(server->GetCombinations()).ToTree();
    wsOut["payload"]["session"]        = sessions["session"];
    wsOut["payload"]["sessions"]       = sessions["sessions"];
    wsOut["payload"]["pads"]           = server->GetPads();
    httpOut["result"]                  = "success";
    httpOut["message"]                 = "Room sessions and drawings cleared";
  };

  handlers["ndmspc/state"] = [](std::string method, json & httpIn, json & httpOut, json & wsOut,
                         std::map<std::string, TObject *> & /*inputs*/) {
    auto server = Ndmspc::gNHttpServer;

    if (method.find("GET") != std::string::npos) {
      // Return current server workspaces and state, and inspector entries
      try {
        auto schema = server->GetInspectorSchema();

        httpOut["result"] = "success";
        httpOut["payload"]["title"] = schema["title"];
        httpOut["payload"]["inspector"] = schema["inspector"];
        httpOut["payload"]["metadata"] = schema["metadata"];
        httpOut["payload"]["state"]["heartbeat"] = server->GetHeartbeatMs();
        // What the room is doing right now: a read-only viewer (or one that just arrived) otherwise
        // cannot tell a room that is busy from one that is idle.
        httpOut["payload"]["state"]["busyActions"] = server->BusyActions();
        // What is running, and since when (see NHttpServer::BusyActionsList): what a viewer that did not
        // start the work reads, alongside the count.
        httpOut["payload"]["state"]["busy"] = server->BusyActionsList();
        httpOut["payload"]["combinations"] = Ndmspc::NInstanceTree(server->GetCombinations()).ToTree();
        NLogInfo("State GET inspector: %s", schema["inspector"].dump().c_str());
      }
      catch (const std::exception & e) {
        NLogError("Error during state GET: %s", e.what());
        httpOut = json::object();
        httpOut["result"] = "failure";
        httpOut["error"] = std::string("Error during state GET: ") + e.what();
      }
    }
    else if (method.find("PATCH") != std::string::npos) {
      // Allow runtime changes to server state, e.g. heartbeat timeout
      try {
        if (httpIn.contains("heartbeat") && httpIn["heartbeat"].is_number()) {
          int hb = httpIn["heartbeat"].get<int>();
          server->SetHeartbeatMs(hb);
          httpOut["result"] = "success";
          httpOut["heartbeat"] = hb;
        } else {
          httpOut["result"] = "failure";
          httpOut["error"] = "Missing or invalid 'heartbeat' field";
        }
      } catch (const std::exception & e) {
        NLogError("Error during state PATCH: %s", e.what());
        httpOut["result"] = "failure";
        httpOut["error"] = std::string("Error during state PATCH: ") + e.what();
      }
    }
    else if (method.find("DELETE") != std::string::npos) {
      NLogInfo("Resetting API history and clearing all objects");
      try {
        server->ResetServer();
        // Every other view is still showing the drawings the room just forgot. The pads go out with the
        // answer, as they do for a Clear all (`ndmspc/pads`), so each client empties with the room rather
        // than keeping a view of things it no longer holds.
        wsOut["payload"]["pads"] = server->GetPads();
        httpOut["result"] = "success";
        httpOut["message"] = "API history and objects reset successfully";
      } catch (const std::exception & e) {
        NLogError("Error during state reset: %s", e.what());
        httpOut["result"] = "failure";
        httpOut["error"] = std::string("Error during state reset: ") + e.what();
      }
    }
    else {
      httpOut["error"] = "Unsupported HTTP method for state action";
      httpOut["result"] = "failure";
    }
  };

  handlers["ndmspc/group"] = [](std::string method, json & httpIn, json & httpOut, json & wsOut,
                         std::map<std::string, TObject *> & /*inputs*/) {
    auto server = Ndmspc::gNHttpServer;

    if (method.find("GET") != std::string::npos) {
      httpOut["result"]             = "success";
      httpOut["payload"]["group"]   = server->GetGroup();
    }
    else if (method.find("PATCH") != std::string::npos || method.find("POST") != std::string::npos) {
      // One room, one tool: everyone looking at it sees the same pipeline, so a switch is told to every
      // client (the payload rides the broadcast) rather than kept to the one that made it. It is also
      // what a client that joins later is handed (see NHttpServer::SessionState).
      const std::string group = httpIn.value("group", std::string());
      server->SetGroup(group);
      wsOut["payload"]["group"]   = group;
      httpOut["result"]           = "success";
      httpOut["payload"]["group"] = group;

      // Picking a tool is a client saying which tool it is about to use, so that group's macros are
      // loaded here rather than on its first action: the load lands while the user is still filling
      // the form, and the first Run pays nothing. Best effort - a group whose macro is already loaded,
      // or one with no macro of its own, is a no-op, and a failure only means the tool loads on its
      // first call as it did before.
      if (Ndmspc::gNdmspcGroupLoader != nullptr && !group.empty()) {
        Ndmspc::gNdmspcGroupLoader(group);
      }

      // A session belongs to a group, so the room's session follows the group it is looking at: that
      // group's own session becomes the one everyone is on. Otherwise a group with sessions would have
      // no current one - and nothing to show as its name - until somebody picked one.
      const std::string session = server->GroupSession(group);
      if (!session.empty()) {
        server->ActivateSession(session);
        wsOut["payload"]["session"]  = session;
        wsOut["payload"]["sessions"] = server->SessionList()["sessions"];
      }
    }
    else {
      httpOut["result"] = "failure";
      httpOut["error"]  = "Unsupported HTTP method for group action";
    }
  };

  Ndmspc::RegisterMcpTool("ndmspc/session", {
      .description = "The room's sessions: GET lists them and the one the room is on, PATCH makes one "
                     "the room's (and renames it when given a `name`), or starts a fresh one for a "
                     "group with `new` - whose first step then fills it.",
      .methods     = {"GET", "PATCH", "POST"},
      .control     = "session",
      .explorer    = false, // a platform control: the room's own chrome drives it, no tool to offer
  });

  handlers["ndmspc/session"] = [](std::string method, json & httpIn, json & httpOut, json & wsOut,
                           std::map<std::string, TObject *> & /*inputs*/) {
    auto server = Ndmspc::gNHttpServer;

    if (method.find("GET") != std::string::npos) {
      httpOut["result"]  = "success";
      httpOut["payload"] = server->SessionList();
      return;
    }
    if (method.find("PATCH") != std::string::npos || method.find("POST") != std::string::npos) {
      // A rename rides along when one is given: what the session is called, not what it is (see
      // NHttpServer::RenameSession).
      const std::string name = httpIn.value("name", std::string());
      // Or a fresh session for a group: the room starts it, names it, and it becomes the one everybody
      // is on - its first step then fills it rather than starting a session of its own (StartSession).
      std::string session = httpIn.value("session", std::string());
      if (session.empty() && httpIn.value("new", false)) {
        session = server->StartSession(httpIn.value("group", std::string()), name);
      }
      if (session.empty() || !server->ActivateSession(session)) {
        httpOut["result"] = "failure";
        httpOut["error"]  = "not a session of this room: '" + session + "'";
        return;
      }
      if (!name.empty() && !server->RenameSession(session, name)) {
        httpOut["result"] = "failure";
        httpOut["error"]  = "not a session of this room: '" + session + "'";
        return;
      }
      // Told to every client, so they all follow the same session (the tree's active path moved) and
      // their picker shows the list as it now stands.
      const json list                  = server->SessionList();
      wsOut["payload"]["session"]      = session;
      wsOut["payload"]["sessions"]     = list["sessions"];
      wsOut["payload"]["combinations"] = Ndmspc::NInstanceTree(server->GetCombinations()).ToTree();
      // Re-publish what each session has drawn: switching the room's session is "show this one", and a
      // client that did not draw it - or joined after it was drawn - is handed the pads rather than an
      // empty view (see NHttpServer::SessionState, which hands a joining client the same).
      wsOut["payload"]["pads"] = server->GetPads();
      httpOut["result"]        = "success";
      httpOut["payload"]       = list;
      return;
    }
    httpOut["result"] = "failure";
    httpOut["error"]  = "Unsupported HTTP method for session action";
  };

  Ndmspc::RegisterMcpTool("ndmspc/macro", {
      .description = "Write a combination out as a runnable ROOT macro: GET answers with the macro's source "
                     "and the file name it wants, for the combination that is active - or for the one named "
                     "with `combination` (the node ids from a root down to a step). It only reads: no step is "
                     "replayed for it, no node is created and nothing is added to the room's history.",
      .methods     = {"GET"},
      .inputSchema = {{"properties",
                       {{"combination",
                         {{"type", "array"},
                          {"items", {{"type", "string"}}},
                          {"description", "The node ids from a root down to the step to write, for a combination "
                                          "that is not the active one."}}},
                        {"fileUrl",
                         {{"type", "boolean"},
                          {"description",
                           "Write a stored file as its URL (default true), so the macro can read it from "
                           "anywhere; false writes the plain name, for a copy kept beside the macro."}}}}}},
      .control     = "macro",
      .explorer    = false, // a platform control: the room's own chrome drives it, no tool to offer
  });

  Ndmspc::RegisterMcpTool("ndmspc/logs", {
      .description = "The room's recent log lines - what the server has been doing (processing steps, "
                     "warnings, errors), oldest first. `after` is the cursor from the previous answer: "
                     "only newer lines are returned, so polling moves no traffic while nothing is "
                     "logged. `limit` caps the answer (default 100, at most 1000). DELETE forgets the "
                     "lines kept so far and answers with the cursor to continue from.",
      .methods     = {"GET", "DELETE"},
      .inputSchema = {{"properties",
                       {{"after",
                         {{"type", "integer"},
                          {"description", "Return only lines newer than this cursor (from the previous "
                                          "answer's `last`; 0 asks for the tail)."}}},
                        {"limit",
                         {{"type", "integer"},
                          {"description", "How many of the newest lines to return (default 100)."}}}}}},
      .control     = "logs",
      .explorer    = false, // a platform control: the room's own chrome reads it, no tool to offer
  });

  handlers["ndmspc/logs"] = [](std::string method, json & httpIn, json & httpOut, json & /*wsOut*/,
                               std::map<std::string, TObject *> & /*inputs*/) {
    if (method.find("DELETE") != std::string::npos) {
      Ndmspc::NLogger::ClearRecentLines();
      httpOut["result"]             = "success";
      httpOut["payload"]["cleared"] = true;
      // The sequence keeps increasing across a clear, so this is the cursor to continue from: a
      // client that stores it asks only for what is logged from now on.
      httpOut["payload"]["last"] = Ndmspc::NLogger::LastLogSeq();
      return;
    }
    if (method.find("GET") == std::string::npos) {
      httpOut["result"] = "failure";
      httpOut["error"]  = "Unsupported HTTP method for ndmspc/logs: use GET to read, DELETE to clear";
      return;
    }

    // A GET is usually called with `?after=…&limit=…`, which the server passes as `_query` rather
    // than as the body; a programmatic caller may post the same values instead.
    auto numberArgument = [&httpIn](const char * name) -> long long {
      if (!httpIn.is_object()) return 0;
      if (httpIn.contains(name) && httpIn[name].is_number_integer()) {
        return httpIn[name].get<long long>();
      }
      if (httpIn.contains("_query") && httpIn["_query"].is_string()) {
        const std::string query = httpIn["_query"].get<std::string>();
        const std::string key   = std::string(name) + "=";
        const auto        at    = query.find(key);
        if (at != std::string::npos) {
          return std::strtoll(query.c_str() + at + key.size(), nullptr, 10);
        }
      }
      return 0;
    };

    const long long requestedAfter  = numberArgument("after");
    const long long requestedLimit  = numberArgument("limit");
    const unsigned long long after  = requestedAfter > 0 ? static_cast<unsigned long long>(requestedAfter) : 0;
    size_t                   limit  = requestedLimit > 0 ? static_cast<size_t>(requestedLimit) : 100;
    if (limit > 1000) limit = 1000;

    unsigned long long last  = 0;
    bool               reset = false;
    const std::vector<std::string> lines = Ndmspc::NLogger::LogSince(after, limit, last, reset);
    httpOut["result"]            = "success";
    httpOut["payload"]["lines"]  = lines;
    httpOut["payload"]["count"]  = lines.size();
    httpOut["payload"]["last"]   = last;
    httpOut["payload"]["reset"]  = reset;
  };

  handlers["ndmspc/macro"] = [](std::string method, json & httpIn, json & httpOut, json & /*wsOut*/,
                                std::map<std::string, TObject *> & /*inputs*/) {
    auto server = Ndmspc::gNHttpServer;
    if (server == nullptr) {
      httpOut["result"] = "failure";
      httpOut["error"]  = "No server to write a macro from";
      return;
    }
    if (method.find("GET") == std::string::npos) {
      httpOut["result"] = "failure";
      httpOut["error"]  = "Unsupported HTTP method for macro: it only reads, so use GET";
      return;
    }

    // A GET body is optional, so the arguments are read from a request that may have none.
    const json args = httpIn.is_object() ? httpIn : json::object();

    // Read-only by construction: the tree is read where it stands. Nothing is materialized for it, no
    // node is created and no history entry is appended - which is what makes asking for a macro free.
    Ndmspc::NInstanceTree tree(server->GetCombinations());

    std::vector<std::string> path;
    if (args.contains("combination") && args["combination"].is_array()) {
      for (const auto & id : args["combination"]) {
        if (id.is_string()) path.push_back(id.get<std::string>());
      }
    }
    // The room's own combination: the live chain of the group it is looking at (what its views show),
    // or the path it selected when it is on no group in particular.
    if (path.empty()) path = tree.Active(server->GetGroup());
    if (path.empty()) path = tree.Active();
    if (path.empty()) {
      httpOut["result"] = "failure";
      httpOut["error"]  = "No combination to write: nothing has been opened in this room yet";
      return;
    }

    std::vector<Ndmspc::NMacroStep> steps;
    for (const auto & id : path) {
      if (!tree.Has(id)) {
        httpOut["result"] = "failure";
        httpOut["error"]  = "not a step of this room: '" + id + "'";
        return;
      }
      // The step's arguments *and* what it recorded for itself: a line may read either (`{{ file }}`,
      // `{{ state.point }}`), and the second is the only place a resolved drill lives.
      steps.push_back({tree.Action(id), tree.Params(id), tree.State(id)});
    }

    // A file that is one of the room's stored files is written as its URL: the macro is run on a
    // machine that has no such file, and /api/file reads it over http(s) (see NHttpServer::FileUrl).
    // Only the text changes - the recorded node keeps the path the room itself opened. The base is
    // the address this request was made to, which is what a server outside Kubernetes has instead of
    // a configured public one (see NHttpServer::RequestBase).
    //
    // `fileUrl` picks the form the user wants: the URL (the default, so the macro runs anywhere), or
    // the plain name - for someone who keeps a copy of that file beside the macro and would rather
    // have it read that one. `fileUrls` says whether a URL exists at all, so a client can offer the
    // choice only where it means something. A GET carries its arguments in the query (the server
    // passes that as `_query`), a caller that posts it may put them in the body.
    bool fileUrl = true;
    if (args.contains("fileUrl") && args["fileUrl"].is_boolean()) {
      fileUrl = args["fileUrl"].get<bool>();
    }
    else if (args.contains("_query") && args["_query"].is_string()) {
      const std::string query = args["_query"].get<std::string>();
      if (query.find("fileUrl=false") != std::string::npos || query.find("fileUrl=0") != std::string::npos) {
        fileUrl = false;
      }
    }
    const std::string base     = args.value("_base", std::string());
    bool              fileUrls = false;
    for (auto & step : steps) {
      if (!step.params.is_object()) continue;
      const auto file = step.params.find("file");
      if (file == step.params.end() || !file->is_string()) continue;
      const std::string url = server->FileUrl(file->get<std::string>(), base);
      if (url.empty()) continue;
      fileUrls = true;
      if (fileUrl) *file = url;
    }

    // What a session is called is the room's (see RenameSession), and it names the macro: ROOT names a
    // macro after the function in it, so the label becomes an identifier and the file follows it. The list is
    // **held**: the room builds it for this call, and reading it through a temporary (`SessionList()["sessions"]`
    // in the loop) leaves the loop on an object that has already been destroyed - the one thing that made this
    // name a node id on one machine and the session's name on another.
    const json  sessions = server->SessionList()["sessions"];
    std::string label;
    for (const auto & one : sessions) {
      if (one.value("id", std::string()) == path.front()) label = one.value("label", std::string());
    }
    if (label.empty()) {
      const std::string group = Ndmspc::NInstanceTree::GroupOf(steps.front().action);
      label                   = group.empty() ? path.front() : group + " " + path.front();
    }

    const Ndmspc::NMacroDocument doc = Ndmspc::BuildCombinationMacro(steps, label);
    httpOut["result"]                = "success";
    httpOut["payload"]["name"]       = doc.name + ".C";
    httpOut["payload"]["macro"]      = doc.text;
    // Whether a stored file here can be named by URL at all: a client offers the choice of form only
    // when it can make a difference (`fileUrl` picks it).
    httpOut["payload"]["fileUrls"] = fileUrls;
  };

  // Load the tool macro behind one action, without running it. A tool that a deployment deferred
  // otherwise loads inside the first real call made to it, so that call pays for the load; a client
  // that knows which tool its user just picked can ask for it here instead, at a moment when
  // nothing is waiting on the answer. A separate action rather than the tool's own entry action:
  // this touches no room state, and it works for a macro that declares no tool group at all.
  Ndmspc::RegisterMcpTool("ndmspc/warmup", {
      .description = "Load the tool macro behind one action, so its first real call does not pay for the "
                     "load. Answers with whether the action can now be handled, and how long it took.",
      .methods     = {"POST"},
      .inputSchema = {{"properties",
                       {{"action",
                         {{"type", "string"},
                          {"description", "The handler key to make available, e.g. 'ndmspc/ngnt/map'."}}}}}},
      .control     = "warmup",
      .explorer    = false, // a platform control: a client calls it for a tool, there is no step to offer
  });

  handlers["ndmspc/warmup"] = [](std::string method, json & httpIn, json & httpOut, json & /*wsOut*/,
                                 std::map<std::string, TObject *> & /*inputs*/) {
    auto server = Ndmspc::gNHttpServer;
    if (server == nullptr) {
      httpOut["result"] = "failure";
      httpOut["error"]  = "No server to load a tool on";
      return;
    }
    if (method.find("POST") == std::string::npos) {
      httpOut["result"] = "failure";
      httpOut["error"]  = "Unsupported HTTP method for warmup: use POST";
      return;
    }

    const json        args   = httpIn.is_object() ? httpIn : json::object();
    const std::string action = args.value("action", std::string());
    if (action.empty()) {
      httpOut["result"] = "failure";
      httpOut["error"]  = "warmup needs an 'action' naming the handler key to load";
      return;
    }

    // Timed here rather than in the caller: what a client wants to know is what the wait cost, and
    // the resolver is where the work happens. An action already served answers in microseconds, so
    // warming a tool twice is visibly free.
    const auto start  = std::chrono::steady_clock::now();
    const bool loaded = server->ResolveAction(action);
    const auto elapsedMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();

    httpOut["result"]            = "success";
    httpOut["payload"]["action"] = action;
    httpOut["payload"]["loaded"] = loaded;
    httpOut["payload"]["ms"]     = static_cast<long long>(elapsedMs);
  };

  return true;
}

} // namespace Ndmspc
