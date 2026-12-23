/**************************************************************************/
/*  agent_mcp_server.cpp                                                  */
/**************************************************************************/

#include "agent_mcp_server.h"

#include "../agent_bridge.h"
#include "agent_dock.h"
#include "agent_process.h"

#include "core/config/project_settings.h"
#include "core/crypto/crypto_core.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/image.h"
#include "core/io/json.h"
#include "core/io/resource_loader.h"
#include "core/object/class_db.h"
#include "core/object/script_language.h"
#include "core/object/callable_mp.h"
#include "core/os/time.h"
#include "core/version.h"
#include "editor/debugger/editor_debugger_node.h"
#include "editor/debugger/script_editor_debugger.h"
#include "editor/editor_data.h"
#include "editor/editor_interface.h"
#include "editor/editor_log.h"
#include "editor/editor_node.h"
#include "editor/editor_undo_redo_manager.h"
#include "editor/file_system/editor_file_system.h"
#include "editor/settings/editor_settings.h"
#include "main/main.h"
#include "scene/main/scene_tree.h"
#include "scene/main/viewport.h"
#include "scene/main/window.h"
#include "scene/scene_string_names.h"
#include "scene/resources/packed_scene.h"
#include "servers/display/display_server.h"

static constexpr int DEFAULT_PORT = 24700;
static constexpr int MAX_REQUEST = 32 * 1024 * 1024;
static constexpr uint64_t STREAM_AFTER_MS = 5000;
static constexpr uint64_t STREAM_PING_MS = 10000;
static const char *PROTOCOLS[] = { "2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05" };

static uint64_t _now() {
	return OS::get_singleton()->get_ticks_msec();
}

static String _json(const Variant &p_v) {
	return JSON::stringify(p_v, "", false);
}

static String _brief(const String &p_s, int p_n) {
	String s = p_s.replace("\n", " ");
	return s.length() > p_n ? s.substr(0, p_n) + "..." : s;
}

static Dictionary _text_item(const String &p_text) {
	Dictionary d;
	d["type"] = "text";
	d["text"] = p_text;
	return d;
}

static Dictionary _image_item(const Vector<uint8_t> &p_bytes, const String &p_mime) {
	Dictionary d;
	d["type"] = "image";
	d["data"] = CryptoCore::b64_encode_str(p_bytes.ptr(), p_bytes.size());
	d["mimeType"] = p_mime;
	return d;
}

static Vector<String> _split_args(const Variant &p_v) {
	Vector<String> out;
	if (p_v.get_type() == Variant::ARRAY || p_v.get_type() == Variant::PACKED_STRING_ARRAY) {
		Array a = p_v;
		for (const Variant &e : a) {
			out.push_back(String(e));
		}
	} else if (p_v.get_type() == Variant::STRING) {
		for (const String &s : String(p_v).split(" ", false)) {
			out.push_back(s);
		}
	}
	return out;
}

// ------------------------------------------------------------------------------------------------------------------
// The debugger plugin: the game side's messages

bool AgentDebuggerPlugin::capture(const String &p_message, const Array &p_data, int p_session) {
	if (server) {
		server->on_debugger_message(p_message, p_data, p_session);
	}
	return true;
}

// ------------------------------------------------------------------------------------------------------------------
// Start, stop, the frame loop

void AgentMCPServer::_start() {
	start_attempted = true;
	if (DisplayServer::get_singleton()->get_name() == "headless") {
		return; // (imports, bakes: no server)
	}
	String env = OS::get_singleton()->get_environment("AGENT_BRIDGE_PORT");
	port = env.is_empty() ? DEFAULT_PORT : env.to_int();
	if (port <= 0) {
		if (dock) {
			dock->set_status("MCP server off (AGENT_BRIDGE_PORT=0)");
		}
		return;
	}
	AgentBridge::get_singleton()->set_live_sink(callable_mp(this, &AgentMCPServer::_on_live_message));
	server.instantiate();
	Error err = server->listen(port, IPAddress("127.0.0.1"));
	url = vformat("http://127.0.0.1:%d/mcp", port);
	if (err != OK) {
		EditorNode::get_log()->add_message(vformat("--- Agent MCP server: can't listen on 127.0.0.1:%d (another editor has it?) ---", port), EditorLog::MSG_TYPE_EDITOR);
		if (dock) {
			dock->set_status(vformat("MCP server NOT listening: port %d is taken", port));
		}
		server.unref();
		return;
	}
	listening = true;
	OS::get_singleton()->set_environment("AGENT_BRIDGE_EDITOR", url); // games started from here attach (AgentBridge::initialize)
	_load_cached_commands();
	_build_tools();
	// (the debugger's server kept open: a Play or Stop in the run bar would otherwise close the agents' game sessions)
	EditorDebuggerNode::get_singleton()->set_keep_open(true);
	EditorNode::get_log()->add_message("--- Agent MCP server on " + url + " ---", EditorLog::MSG_TYPE_EDITOR);
	_update_dock();
}

void AgentMCPServer::_stop() {
	if (server.is_valid()) {
		server->stop();
		server.unref();
	}
	listening = false;
	conns.clear();
}

void AgentMCPServer::_notification(int p_what) {
	switch (p_what) {
		case NOTIFICATION_EXIT_TREE: {
			_stop();
		} break;
		case NOTIFICATION_INTERNAL_PROCESS: {
			released.clear();
			if (!start_attempted) {
				if (EditorNode::get_singleton()->is_editor_ready()) {
					_start();
				}
				return;
			}
			if (!listening) {
				return;
			}
			_poll();
			_jobs_tick();
			if (_now() - last_instance_poll > 400) {
				last_instance_poll = _now();
				_instances_tick();
				_update_dock();
			}
			// (while agents are working the editor's loop runs fast, whether or not it has the focus)
			bool busy = !jobs.is_empty();
			for (const KeyValue<int, Conn> &kv : conns) {
				busy = busy || kv.value.busy;
			}
			if (busy) {
				OS::get_singleton()->set_low_processor_usage_mode_sleep_usec(1000);
				if (AgentBridge::get_singleton()->is_live()) {
					// (the live world: every frame run is drawn, so waiting for frames and taking pictures works as in a game)
					OS::get_singleton()->set_low_processor_usage_mode(false);
				}
				sleep_tweaked = true;
			} else if (sleep_tweaked) {
				sleep_tweaked = false;
				OS::get_singleton()->set_low_processor_usage_mode(!bool(EDITOR_GET("interface/editor/display/update_continuously")));
				bool focused = DisplayServer::get_singleton()->window_is_focused();
				OS::get_singleton()->set_low_processor_usage_mode_sleep_usec(int(EDITOR_GET(focused ? "interface/editor/timers/low_processor_mode_sleep_usec" : "interface/editor/timers/unfocused_low_processor_mode_sleep_usec")));
			}
		} break;
	}
}

// ------------------------------------------------------------------------------------------------------------------
// HTTP

void AgentMCPServer::_poll() {
	while (server->is_connection_available()) {
		Conn c;
		c.id = next_conn++;
		c.peer = server->take_connection();
		c.peer->set_no_delay(true);
		c.last_msec = _now();
		conns[c.id] = c;
	}
	Vector<int> dead;
	for (KeyValue<int, Conn> &kv : conns) {
		Conn &c = kv.value;
		_poll_conn(c);
		if (c.peer->get_status() != StreamPeerSocket::STATUS_CONNECTED) {
			if (!c.busy) {
				dead.push_back(kv.key);
			}
		} else if (!c.busy && _now() - c.last_msec > 600000) {
			dead.push_back(kv.key);
		}
	}
	for (int id : dead) {
		conns.erase(id);
	}
}

static int _find_header_end(const Vector<uint8_t> &p_buf) {
	const uint8_t *b = p_buf.ptr();
	for (int i = 0; i + 3 < p_buf.size(); i++) {
		if (b[i] == '\r' && b[i + 1] == '\n' && b[i + 2] == '\r' && b[i + 3] == '\n') {
			return i;
		}
	}
	return -1;
}

void AgentMCPServer::_poll_conn(Conn &c) {
	c.peer->poll();
	if (c.peer->get_status() != StreamPeerSocket::STATUS_CONNECTED) {
		return;
	}
	int avail = c.peer->get_available_bytes();
	if (avail > 0) {
		int old = c.buf.size();
		c.buf.resize(old + avail);
		int got = 0;
		c.peer->get_partial_data(c.buf.ptrw() + old, avail, got);
		c.buf.resize(old + got);
		c.last_msec = _now();
	}
	if (c.busy || c.buf.is_empty()) {
		return;
	}
	int hend = _find_header_end(c.buf);
	if (hend < 0) {
		if (c.buf.size() > 65536) {
			c.buf.clear();
			c.peer->disconnect_from_host();
		}
		return;
	}
	String head = String::utf8((const char *)c.buf.ptr(), hend);
	Vector<String> lines = head.split("\r\n");
	Vector<String> first = lines[0].split(" ");
	if (first.size() < 2) {
		c.buf.clear();
		c.peer->disconnect_from_host();
		return;
	}
	HashMap<String, String> headers;
	for (int i = 1; i < lines.size(); i++) {
		int colon = lines[i].find_char(':');
		if (colon > 0) {
			headers[lines[i].substr(0, colon).strip_edges().to_lower()] = lines[i].substr(colon + 1).strip_edges();
		}
	}
	int len = headers.has("content-length") ? headers["content-length"].to_int() : 0;
	if (len < 0 || len > MAX_REQUEST) {
		c.buf.clear();
		c.busy = true;
		_send_http(c.id, 413, "{\"error\":\"too large\"}");
		return;
	}
	if (c.buf.size() < hend + 4 + len) {
		return;
	}
	String body = String::utf8((const char *)c.buf.ptr() + hend + 4, len);
	c.buf = c.buf.slice(hend + 4 + len);
	String path = first[1];
	if (path.contains_char('?')) {
		path = path.substr(0, path.find_char('?'));
	}
	c.busy = true;
	_handle_http(c, first[0].to_upper(), path, headers, body);
}

static String _reason(int p_status) {
	switch (p_status) {
		case 200:
			return "OK";
		case 202:
			return "Accepted";
		case 400:
			return "Bad Request";
		case 403:
			return "Forbidden";
		case 404:
			return "Not Found";
		case 405:
			return "Method Not Allowed";
		case 413:
			return "Payload Too Large";
		default:
			return "Error";
	}
}

void AgentMCPServer::_send_http(int p_conn, int p_status, const String &p_body, const String &p_content_type, const HashMap<String, String> &p_extra) {
	Conn *c = conns.getptr(p_conn);
	if (!c) {
		return;
	}
	if (c->streaming) {
		_send_chunk(*c, "event: message\ndata: " + p_body + "\n\n");
		_send_chunk(*c, String());
		c->streaming = false;
		c->busy = false;
		c->last_msec = _now();
		return;
	}
	CharString b = p_body.utf8();
	String head = vformat("HTTP/1.1 %d %s\r\n", p_status, _reason(p_status));
	if (!p_body.is_empty()) {
		head += "Content-Type: " + p_content_type + "\r\n";
	}
	head += "Content-Length: " + itos(b.length()) + "\r\nConnection: keep-alive\r\nCache-Control: no-store\r\n";
	for (const KeyValue<String, String> &kv : p_extra) {
		head += kv.key + ": " + kv.value + "\r\n";
	}
	head += "\r\n";
	CharString h = head.utf8();
	if (c->peer->get_status() == StreamPeerSocket::STATUS_CONNECTED) {
		c->peer->put_data((const uint8_t *)h.get_data(), h.length());
		if (b.length() > 0) {
			c->peer->put_data((const uint8_t *)b.get_data(), b.length());
		}
	}
	c->busy = false;
	c->last_msec = _now();
}

// One chunk of a streamed answer (an empty one ends it).
void AgentMCPServer::_send_chunk(Conn &c, const String &p_text) {
	if (c.peer->get_status() != StreamPeerSocket::STATUS_CONNECTED) {
		return;
	}
	CharString b = p_text.utf8();
	CharString h = (String::num_int64(b.length(), 16) + "\r\n").utf8();
	c.peer->put_data((const uint8_t *)h.get_data(), h.length());
	if (b.length() > 0) {
		c.peer->put_data((const uint8_t *)b.get_data(), b.length());
	}
	c.peer->put_data((const uint8_t *)"\r\n", 2);
}

// A call still waiting after STREAM_AFTER_MS: the client gives up on a request without an answer (Claude Code: 60 s), so
// its headers go out now as an event stream, kept alive with comments; _send_http puts the result in it.
void AgentMCPServer::_stream_wait(int p_conn) {
	Conn *c = conns.getptr(p_conn);
	if (!c || c->peer->get_status() != StreamPeerSocket::STATUS_CONNECTED) {
		return;
	}
	if (!c->streaming) {
		CharString h = String("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\nConnection: keep-alive\r\nCache-Control: no-store\r\n\r\n").utf8();
		c->peer->put_data((const uint8_t *)h.get_data(), h.length());
		c->streaming = true;
	} else if (_now() - c->last_msec < STREAM_PING_MS) {
		return;
	}
	_send_chunk(*c, ": waiting\n\n");
	c->last_msec = _now();
}

static Variant _clean_id(const Variant &p_id) {
	if (p_id.get_type() == Variant::FLOAT) {
		double f = p_id;
		if (f == Math::floor(f)) {
			return int64_t(f);
		}
	}
	return p_id;
}

void AgentMCPServer::_send_rpc_result(int p_conn, const Variant &p_id, const Variant &p_result, const HashMap<String, String> &p_extra) {
	Dictionary d;
	d["jsonrpc"] = "2.0";
	d["id"] = _clean_id(p_id);
	d["result"] = p_result;
	_send_http(p_conn, 200, _json(d), "application/json", p_extra);
}

void AgentMCPServer::_send_rpc_error(int p_conn, const Variant &p_id, int p_code, const String &p_message, int p_http) {
	Dictionary e;
	e["code"] = p_code;
	e["message"] = p_message;
	Dictionary d;
	d["jsonrpc"] = "2.0";
	d["id"] = _clean_id(p_id);
	d["error"] = e;
	_send_http(p_conn, p_http, _json(d));
}

AgentMCPServer::Session &AgentMCPServer::_session(const String &p_id, const String &p_client) {
	String id = p_id.is_empty() ? String("anonymous") : p_id;
	if (!sessions.has(id)) {
		Session s;
		s.id = id;
		s.client = p_client.is_empty() ? String("(unknown: the editor restarted since it connected?)") : p_client;
		s.created = _now();
		sessions[id] = s;
	}
	Session &s = sessions[id];
	s.last = _now();
	return s;
}

// The session's own, or an earlier one's of the same named agent (it connected again: a shell's every call does).
bool AgentMCPServer::_owns(const String &p_session, const Instance &p_instance) const {
	const Session *s = sessions.getptr(p_session);
	return p_instance.owner == p_session || (s && !s->agent.is_empty() && s->agent == p_instance.agent);
}

String AgentMCPServer::_agent_name(const String &p_session) const {
	const Session *s = sessions.getptr(p_session);
	if (!s) {
		return "?";
	}
	if (!s->agent.is_empty()) {
		return s->agent;
	}
	return s->client.get_slice(" ", 0) + "#" + s->id.substr(0, 4);
}

void AgentMCPServer::_handle_http(Conn &c, const String &p_method, const String &p_path, const HashMap<String, String> &p_headers, const String &p_body) {
	// (only local pages may call: the spec's guard against DNS rebinding)
	if (p_headers.has("origin")) {
		String o = p_headers["origin"];
		if (!(o.begins_with("http://127.0.0.1") || o.begins_with("http://localhost") || o == "null")) {
			_send_http(c.id, 403, "{\"error\":\"origin not allowed\"}");
			return;
		}
	}
	if (p_path == "/health") {
		Dictionary d;
		d["ok"] = true;
		d["server"] = "godot-agent-editor";
		d["sessions"] = sessions.size();
		d["instances"] = _instances_json();
		_send_http(c.id, 200, _json(d));
		return;
	}
	if (p_path != "/mcp" && p_path != "/") {
		_send_http(c.id, 404, "{\"error\":\"the MCP endpoint is /mcp\"}");
		return;
	}
	String sid = p_headers.has("mcp-session-id") ? p_headers["mcp-session-id"] : String();
	if (p_method == "DELETE") {
		sessions.erase(sid);
		_send_http(c.id, 200, "");
		return;
	}
	if (p_method != "POST") {
		HashMap<String, String> extra;
		extra["Allow"] = "POST, DELETE";
		_send_http(c.id, 405, "{\"error\":\"POST JSON-RPC to /mcp (no server-sent stream)\"}", "application/json", extra);
		return;
	}
	Ref<JSON> json;
	json.instantiate();
	if (json->parse(p_body) != OK) {
		_send_rpc_error(c.id, Variant(), -32700, "parse error: " + json->get_error_message(), 400);
		return;
	}
	Variant v = json->get_data();
	if (v.get_type() != Variant::DICTIONARY) {
		_send_rpc_error(c.id, Variant(), -32600, "one JSON-RPC message per request (no batches)", 400);
		return;
	}
	Dictionary m = v;
	if (!m.has("method") || !m.has("id")) {
		_send_http(c.id, 202, ""); // (a notification or a response: accepted)
		return;
	}
	String method = m["method"];
	Variant id = m["id"];
	Dictionary params = m.get("params", Dictionary());
	if (method == "initialize") {
		Dictionary ci = params.get("clientInfo", Dictionary());
		String client = String(ci.get("name", "client")) + " " + String(ci.get("version", ""));
		String want = params.get("protocolVersion", PROTOCOLS[1]);
		String proto = PROTOCOLS[1];
		for (const char *p : PROTOCOLS) {
			if (want == p) {
				proto = want;
			}
		}
		String new_id = String::num_uint64(OS::get_singleton()->get_ticks_usec(), 16) + String::num_uint64(Math::rand(), 16) + String::num_uint64(OS::get_singleton()->get_unix_time(), 16);
		Session &s = _session(new_id, client.strip_edges());
		if (p_headers.has("x-agent")) {
			s.agent = p_headers["x-agent"];
		}
		Dictionary caps;
		Dictionary tcap;
		tcap["listChanged"] = false;
		caps["tools"] = tcap;
		Dictionary info;
		info["name"] = "godot-agent-editor";
		info["version"] = GODOT_VERSION_FULL_BUILD;
		Dictionary r;
		r["protocolVersion"] = proto;
		r["capabilities"] = caps;
		r["serverInfo"] = info;
		r["instructions"] = "The Exodo Engine editor (our fork of Godot 4.7) of this project, running windowed; the user watches every call in its Agents dock. "
							"Call agent_hello with a short name first. Editor tools edit the open scene through the editor's undo "
							"history. play starts a game instance (the editor's own binary, debugger attached; game switches go "
							"in `switches`); game_* tools drive the running game (screenshot, eval, tree, get/set, camera, input, "
							"monitors, record); cmd_* and game_command run the project's own commands (game_commands lists them). "
							"Stop your game instances when done (machine limits).";
		HashMap<String, String> extra;
		extra["Mcp-Session-Id"] = s.id;
		_send_rpc_result(c.id, id, r, extra);
		return;
	}
	Session &s = _session(sid);
	if (s.agent.is_empty() && p_headers.has("x-agent")) {
		s.agent = p_headers["x-agent"];
	}
	if (method == "ping") {
		_send_rpc_result(c.id, id, Dictionary());
	} else if (method == "tools/list") {
		Dictionary r;
		r["tools"] = _tools_json();
		_send_rpc_result(c.id, id, r);
	} else if (method == "tools/call") {
		_call_tool(c.id, id, s.id, params.get("name", ""), params.get("arguments", Dictionary()));
	} else if (method == "resources/list" || method == "resources/templates/list") {
		Dictionary r;
		r[method == "resources/list" ? "resources" : "resourceTemplates"] = Array();
		_send_rpc_result(c.id, id, r);
	} else if (method == "prompts/list") {
		Dictionary r;
		r["prompts"] = Array();
		_send_rpc_result(c.id, id, r);
	} else {
		_send_rpc_error(c.id, id, -32601, "method not found: " + method);
	}
}

// ------------------------------------------------------------------------------------------------------------------
// The tools

void AgentMCPServer::_add_tool(const String &p_name, Kind p_kind, const String &p_op, const String &p_description, const Array &p_params) {
	ToolDef t;
	t.name = p_name;
	t.kind = p_kind;
	t.op = p_op;
	t.description = p_description;
	Dictionary props;
	Array required;
	Array params = p_params;
	if (!params.is_empty() && params[0].get_type() == Variant::STRING) {
		// Array{ P(...) } with one entry copies that entry (C++ brace-init of a single same-type value): wrap it back
		Array w;
		w.push_back(params);
		params = w;
	}
	if (p_kind == KIND_GAME || p_kind == KIND_COMMAND) {
		Array inst;
		inst.push_back("instance");
		inst.push_back("integer");
		inst.push_back("Which game instance (from play / instances); default: your latest, else the latest running.");
		params.push_back(inst);
	}
	for (const Variant &pv : params) {
		Array p = pv;
		ERR_CONTINUE_MSG(p.size() < 3, "agent_bridge: a bad parameter in tool " + p_name);
		Dictionary ps;
		String type = p[1];
		if (type == "string|array") {
			Array types;
			types.push_back("string");
			types.push_back("array");
			ps["type"] = types;
		} else if (type != "any") {
			ps["type"] = type;
		}
		ps["description"] = p[2];
		props[p[0]] = ps;
		if (p.size() > 3 && bool(p[3])) {
			required.push_back(p[0]);
		}
	}
	Dictionary schema;
	schema["type"] = "object";
	schema["properties"] = props;
	if (!required.is_empty()) {
		schema["required"] = required;
	}
	t.schema = schema;
	tools.push_back(t);
}

#define P(m_name, m_type, m_desc) Array{ m_name, m_type, m_desc }
#define R(m_name, m_type, m_desc) Array{ m_name, m_type, m_desc, true }

void AgentMCPServer::_build_tools() {
	tools.clear();
	const String values = "Values: JSON numbers / bools / strings, [x, y, z] for vectors, Godot text such as 'Vector3(1, 2, 3)' or 'Color(1, 0, 0)', 'res://...' for a resource; 'position:x' style sub-properties work.";
	// --- editor
	_add_tool("agent_hello", KIND_EDITOR, "", "Name yourself for the Agents dock (shown beside every call you make). Returns the editor's state.",
			Array{ R("name", "string", "A short name, e.g. 'noa-lights'.") });
	_add_tool("editor_state", KIND_EDITOR, "", "The editor now: project path, the edited scene, open scenes, the selection, game instances, agents.", Array());
	_add_tool("scene", KIND_EDITOR, "", "Scenes in the editor. op list: scene files (dir, filter); open: open `path` (it becomes the edited scene, on screen); save: save the edited scene (as `path` if given).",
			Array{ R("op", "string", "list | open | save"), P("path", "string", "res://... .tscn"), P("dir", "string", "list: only under this folder."), P("filter", "string", "list: only paths containing this.") });
	_add_tool("node", KIND_EDITOR, "", "Query and edit nodes of the edited scene (paths from the scene root, '.' the root). Edits are undoable editor actions; the node is selected so the user sees it. "
			"op tree: indented text from `path` (depth, max_lines, props); find: nodes matching name (wildcards) / type / group; get: properties (`props` names; none: every inspector property); "
			"set: `props` {name: value}; add: under `path` (default root) a `type` (class or class_name) or an instanced `scene`, with `name`, `props`; remove; reparent: to `parent` (keep_global); select. " + values,
			Array{ R("op", "string", "tree | find | get | set | add | remove | reparent | select"), P("path", "string", "The node (add: the parent)."), P("props", "any", "get: [names]; set / add: {name: value}."),
					P("type", "string", "add: a class; find: a class or script class to match."), P("scene", "string", "add: a res:// scene to instance."), P("name", "string", "add: its name; find: a name pattern (* ?)."), P("group", "string", "find: in this group."),
					P("parent", "string", "reparent: the new parent."), P("keep_global", "boolean", "reparent: keep the global transform (default true)."), P("depth", "integer", "tree: levels (default 3)."), P("max_lines", "integer", "tree: default 300."), P("max", "integer", "find: at most (default 200)."), P("props_in_tree", "boolean", "tree: add 3D positions / hidden.") });
	_add_tool("editor_undo", KIND_EDITOR, "", "Undo (or redo) the editor's last action.", Array{ P("redo", "boolean", "Redo instead.") });
	_add_tool("editor_screenshot", KIND_EDITOR, "", "A picture of the editor: the whole window as the user sees it, or only its 3D / 2D viewport.",
			Array{ P("target", "string", "window (default) | 3d | 2d"), P("width", "integer", "Scaled down to this width (default 1600; 0 full size)."), P("save", "string", "Also save it (res://.scratch/<name> or an absolute path).") });
	_add_tool("editor_log", KIND_EDITOR, "", "The editor's own output and errors since a cursor (each reply gives the next cursor).",
			Array{ P("since", "integer", "Cursor (0: the latest lines)."), P("max", "integer", "Lines (default 100)."), P("errors_only", "boolean", "Only errors / warnings.") });
	_add_tool("editor_script", KIND_EDITOR, "", "Run GDScript in the editor (the body of a function; `return` a value; `await` works). In scope: editor (EditorInterface), scene (the edited root), undo (EditorUndoRedoManager), fs (EditorFileSystem).",
			Array{ R("code", "string", "GDScript statements, tab- or space-indented consistently.") });
	_add_tool("world", KIND_EDITOR, "", "The live world: the game's own world running inside the editor, shared by every agent and the user, for looking, placing, lighting, shaders and models with no game started. op start: build it (about 10 s; `switches` the game's, e.g. 'day'); stop; restart; restart also takes in a rebuilt world engine (its DLL); state: what's loaded, who has a seat where; seat: your camera put somewhere (`cam`). Everyone has a camera of their own in it, kept between calls; calls from several agents take turns. Once it's up, game_* and cmd_* tools act on it unless you have a game of your own running (or pass instance).",
			Array{ R("op", "string", "start | stop | restart | state | seat"), P("scene", "string", "start: 'world' (default) or a res:// scene."), P("switches", "string", "start: the game's switches."), P("cam", "string|array", "x,y,z,yaw,pitch"), P("args", "object", "Anything else the op takes.") });
	_add_tool("fs", KIND_EDITOR, "", "The project's files. op scan: rescan (new / changed files imported), waits until done; reimport: these `paths` now.",
			Array{ R("op", "string", "scan | reimport"), P("paths", "array", "reimport: res:// paths.") });
	// --- play
	_add_tool("play", KIND_PLAY, "", "Start a game instance: the editor's own binary, windowed, the debugger attached (the game_* tools then reach it). Waits for the game's first frame. Game switches (the project's own, after `--`) go in `switches`. Audio off unless `audio`.",
			Array{ P("scene", "string", "'main' (default), 'current' (the edited scene) or a res:// scene."), P("switches", "string|array", "The game's switches, e.g. 'nonpc cb_nosmoke quality=2'."), P("flags", "string|array", "Godot flags, e.g. '--resolution 1600x900'."), P("full", "boolean", "The main scene's full start, as a player gets it: without the project's agent switches (setting agent_bridge/main_switches, a quick boot)."), P("audio", "boolean", "Keep sound (default off: --audio-driver Dummy)."), P("max_seconds", "integer", "Time cap: killed after this (default 1800)."), P("kill_on_script_error", "boolean", "Kill it on a SCRIPT ERROR / Parse Error in a project script (default false: errors come back in results and the dock)."), P("wait", "boolean", "Wait for the game's first frame (default true)."), P("wait_seconds", "integer", "How long (default 300).") });
	_add_tool("stop", KIND_PLAY, "", "Stop game instances (default: yours).", Array{ P("instance", "integer", "This one."), P("all", "boolean", "Every running instance.") });
	_add_tool("instances", KIND_PLAY, "", "The game instances: id, agent, scene, pid, state, switches, errors.", Array{ P("all", "boolean", "Every one that has ended too (default: the last 3).") });
	// --- game
	_add_tool("game_screenshot", KIND_GAME, "screenshot", "A picture of the running game: its window (what the player sees), or through a given `camera`, or one object `isolate`d (everything else and the screen layers hidden, framed from yaw / pitch).",
			Array{ P("camera", "string", "A Camera3D's node path to look through."), P("isolate", "string", "A node path: only it drawn, framed."), P("yaw", "number", "isolate: view direction (default 35)."), P("pitch", "number", "isolate: default -20."), P("fov", "number", "isolate: default 40."),
					P("width", "integer", "Scaled down to this width (default 1280; 0 full size)."), P("frames", "integer", "Frames to let run first (default 1)."), P("save", "string", "Also save at full size (res://.scratch/<name>.png or an absolute path)."), P("format", "string", "jpg (default) or png (exact pixels; slower).") });
	_add_tool("game_eval", KIND_GAME, "eval", "Evaluate in the running game: `expr` an Expression (root, scene, tree, camera, the engine's singletons and autoloads by name; scene is its base), or `code` GDScript statements (a function body: `return` a value, `await` works; root, scene, tree, camera in scope). Returned Images come back as pictures.",
			Array{ P("expr", "string", "An expression."), P("code", "string", "GDScript statements.") });
	_add_tool("game_node", KIND_GAME, "node", "Query and change nodes in the running game, live (not saved). Paths from the current scene, or /root/... (autoloads by name). "
			"op tree: indented text (depth, max_lines, props); find: by name pattern / type / group; get: properties (`props` names; none: every inspector property); set: `props` {name: value}; call: `method` with `args` (awaits a coroutine). " + values,
			Array{ R("op", "string", "tree | find | get | set | call"), P("path", "string", "The node (default the current scene)."), P("props", "any", "get: [names]; set: {name: value}."), P("method", "string", "call: the method."), P("args", "array", "call: arguments."),
					P("name", "string", "find: a name pattern (* ?)."), P("type", "string", "find: a class or script class."), P("group", "string", "find: in this group."), P("depth", "integer", "tree: levels (default 3)."), P("max_lines", "integer", "tree: default 300."), P("max", "integer", "find: at most (default 200).") });
	_add_tool("game_camera", KIND_GAME, "camera", "Look from a free camera in the running game (held over the game's own cameras until release). yaw 0 looks toward -Z, pitch up positive (degrees). Returns the camera as x,y,z,yaw,pitch and, with shot, a picture.",
			Array{ P("cam", "string|array", "x,y,z[,yaw,pitch]"), P("pos", "array", "[x, y, z]"), P("yaw", "number", "Degrees."), P("pitch", "number", "Degrees."), P("look_at", "array", "[x, y, z] to face."), P("fov", "number", "Degrees."), P("hide_ui", "boolean", "Hide the game's CanvasLayers (HUD, subtitles) while overriding."), P("shot", "boolean", "Return a picture after settle_frames."), P("settle_frames", "integer", "Frames before answering (default 2)."), P("width", "integer", "Picture width (default 1280)."), P("release", "boolean", "Back to the game's own camera.") });
	_add_tool("game_input", KIND_GAME, "input", "Send input to the running game as real events (_input handlers and Input polling alike): an action (InputMap name), a key ('W', 'Space', 'Escape', 'Shift+F2'), a mouse button or mouse motion. Pressed for `frames` frames then released, unless `keep` / `pressed`.",
			Array{ P("action", "string", "Input action."), P("key", "string", "Key name."), P("mouse_button", "any", "'left' / 'right' / 'middle' / 'wheel_up' / 'wheel_down' or 1-5."), P("position", "array", "[x, y] for a mouse button."), P("mouse_motion", "array", "[dx, dy] relative motion."), P("frames", "integer", "Held frames (default 2)."), P("keep", "boolean", "Leave it pressed."), P("pressed", "boolean", "Send only this state (press or release)."), P("after", "integer", "Frames to run after (default 1)."), P("shot", "boolean", "Return a picture at the end.") });
	_add_tool("game_wait", KIND_GAME, "wait", "Let the running game run for frames or seconds (then maybe a picture).",
			Array{ P("frames", "integer", "Frames."), P("seconds", "number", "Seconds (at the current frame rate)."), P("shot", "boolean", "A picture at the end."), P("width", "integer", "Picture width.") });
	_add_tool("game_monitors", KIND_GAME, "monitors", "Performance of the running game: fps, process / physics ms, draw calls, primitives, nodes, video / texture / buffer memory (MB). With frames: frame / GPU / CPU-render ms over that many frames (mean, p50, p95, max); passes: GPU ms per render pass.",
			Array{ P("frames", "integer", "Measure over this many frames (0: an instant reading)."), P("warmup", "integer", "Frames skipped first (default 6)."), P("passes", "boolean", "GPU time per render pass (the fork's frame profile).") });
	_add_tool("game_pause", KIND_GAME, "pause", "Suspend (or resume) the running game: everything stops, as the editor's Game view pause.", Array{ P("on", "boolean", "true: suspend (default); false: resume.") });
	_add_tool("game_step", KIND_GAME, "step", "Run one frame of a suspended game (then maybe a picture).", Array{ P("shot", "boolean", "A picture after it."), P("width", "integer", "Picture width.") });
	_add_tool("game_record", KIND_GAME, "record", "Record a clip of the running game: frames to res://.scratch/agent_clips/<name>/ (JPEG), the game's clock stepped 1/fps a frame so motion keeps time, an mp4 if ffmpeg is on the PATH; returns a contact sheet.",
			Array{ P("seconds", "number", "Length (default 3)."), P("fps", "number", "Default 30."), P("width", "integer", "Frame width (default 960)."), P("name", "string", "Folder name."), P("fixed", "boolean", "Step the clock 1/fps a frame (default true).") });
	_add_tool("game_log", KIND_GAME, "log", "The running game's output and errors since a cursor (each reply gives the next cursor).",
			Array{ P("since", "integer", "Cursor (0: the latest)."), P("max", "integer", "Lines (default 100)."), P("errors_only", "boolean", "Only errors / warnings.") });
	_add_tool("game_command", KIND_GAME, "command", "The project's own commands in the running game (registered with AgentBridge.register_command; also offered as cmd_<name> tools once seen). No name: the list of them with their arguments.",
			Array{ P("name", "string", "Command name (none: list them)."), P("args", "object", "Its arguments.") });
	// --- the project's commands, as last seen in a game
	for (const Variant &cv : cached_commands) {
		Dictionary c = cv;
		String name = c.get("name", "");
		if (name.is_empty()) {
			continue;
		}
		Array params;
		Dictionary cp = c.get("params", Dictionary());
		for (const KeyValue<Variant, Variant> &kv : cp) {
			params.push_back(P(String(kv.key), "any", String(kv.value)));
		}
		_add_tool("cmd_" + name, KIND_COMMAND, name, String(c.get("description", "")) + " (the project's command `" + name + "`; needs a running game that registers it)", params);
	}
}

#undef P
#undef R

Array AgentMCPServer::_tools_json() const {
	Array a;
	for (const ToolDef &t : tools) {
		Dictionary d;
		d["name"] = t.name;
		d["description"] = t.description;
		d["inputSchema"] = t.schema;
		a.push_back(d);
	}
	return a;
}

void AgentMCPServer::_load_cached_commands() {
	String path = ProjectSettings::get_singleton()->get_project_data_path().path_join("agent_bridge_commands.json");
	if (!FileAccess::exists(path)) {
		return;
	}
	Variant v = JSON::parse_string(FileAccess::get_file_as_string(path));
	if (v.get_type() == Variant::ARRAY) {
		cached_commands = v;
	}
}

void AgentMCPServer::_save_cached_commands() {
	String path = ProjectSettings::get_singleton()->get_project_data_path().path_join("agent_bridge_commands.json");
	Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
	if (f.is_valid()) {
		f->store_string(JSON::stringify(cached_commands, "\t"));
	}
}

void AgentMCPServer::_call_tool(int p_conn, const Variant &p_rpc_id, const String &p_session, const String &p_name, const Dictionary &p_args) {
	Job job;
	job.id = next_job++;
	job.conn = p_conn;
	job.rpc_id = p_rpc_id;
	job.session = p_session;
	job.tool = p_name;
	job.args = p_args;
	job.t0 = _now();
	job.deadline = job.t0 + 120000;
	Session &s = _session(p_session);
	s.calls++;
	if (p_name == "agent_hello") {
		s.agent = String(p_args.get("name", "")).strip_edges().substr(0, 40);
	}
	String args = _json(p_args);
	job.row = dock ? dock->add_call(_agent_name(p_session), p_name, _brief(args == "{}" ? String() : args, 200)) : 0;
	if (dock && !dock_shown) {
		dock_shown = true; // the first call of the editor's run brings the Agents dock up (once: the user may close it)
		dock->make_visible();
	}
	const int id = job.id;
	jobs[id] = job;

	const ToolDef *def = nullptr;
	for (const ToolDef &t : tools) {
		if (t.name == p_name) {
			def = &t;
		}
	}
	if (!def) {
		_finish_text(id, "no tool " + p_name + " (tools/list)", true);
		return;
	}
	String err;
	switch (def->kind) {
		case KIND_EDITOR:
			_editor_tool(jobs[id], err);
			break;
		case KIND_PLAY:
			_play_tool(jobs[id], err);
			break;
		case KIND_GAME:
		case KIND_COMMAND:
			_game_tool(jobs[id], *def, err);
			break;
	}
	if (!err.is_empty() && jobs.has(id)) {
		_finish_text(id, err, true);
	}
}

void AgentMCPServer::_finish(int p_job, const Array &p_content, bool p_error, const String &p_summary) {
	Job *j = jobs.getptr(p_job);
	if (!j) {
		return;
	}
	Dictionary r;
	r["content"] = p_content;
	r["isError"] = p_error;
	_send_rpc_result(j->conn, j->rpc_id, r);
	if (dock) {
		dock->finish_call(j->row, !p_error, double(_now() - j->t0), p_summary);
	}
	jobs.erase(p_job);
}

void AgentMCPServer::_finish_text(int p_job, const String &p_text, bool p_error) {
	Array c;
	c.push_back(_text_item(p_text));
	_finish(p_job, c, p_error, p_text);
}

void AgentMCPServer::_finish_json(int p_job, const Variant &p_data) {
	if (p_data.get_type() == Variant::STRING) {
		_finish_text(p_job, p_data);
		return;
	}
	_finish_text(p_job, JSON::stringify(p_data, " ", false));
}

void AgentMCPServer::_script_done(const Variant &p_value, int p_job) {
	if (Job *j = jobs.getptr(p_job)) {
		released.append_array(j->keep);
		j->keep.clear();
	}
	_finish_json(p_job, AgentBridge::to_json(p_value));
}

void AgentMCPServer::_finish_game(int p_job, const Dictionary &p_reply) {
	Job *j = jobs.getptr(p_job);
	if (!j) {
		return;
	}
	if (!bool(p_reply.get("ok", false))) {
		String e = p_reply.get("error", "failed");
		Array le = p_reply.get("log_errors", Array());
		for (const Variant &l : le) {
			e += "\n" + String(l);
		}
		_finish_text(p_job, e, true);
		return;
	}
	Array content;
	Dictionary meta = p_reply.duplicate();
	meta.erase("ok");
	meta.erase("images");
	// (a clip: made into an mp4 when ffmpeg is there)
	if (j->op == "record" && meta.has("data")) {
		Dictionary d = meta["data"];
		String pattern = d.get("pattern", "");
		if (!pattern.is_empty() && bool(j->args.get("mp4", true))) {
			String mp4 = String(d.get("dir", "")).path_join("clip.mp4");
			List<String> fa;
			fa.push_back("-y");
			fa.push_back("-loglevel");
			fa.push_back("error");
			fa.push_back("-framerate");
			fa.push_back(rtos(double(d.get("fps", 30.0))));
			fa.push_back("-i");
			fa.push_back(pattern);
			fa.push_back("-c:v");
			fa.push_back("libx264");
			fa.push_back("-pix_fmt");
			fa.push_back("yuv420p");
			fa.push_back("-crf");
			fa.push_back("18");
			fa.push_back(mp4);
			int code = -1;
			String out;
			Error e = OS::get_singleton()->execute("ffmpeg", fa, &out, &code, true);
			if (e == OK && code == 0) {
				d["mp4"] = mp4;
			} else {
				d["mp4"] = "(no ffmpeg on the PATH, or it failed: the frames are there)";
			}
			meta["data"] = d;
		}
	}
	String text;
	if (meta.size() == 1 && meta.has("data")) {
		Variant d = meta["data"];
		text = d.get_type() == Variant::STRING ? String(d) : JSON::stringify(d, " ", false);
	} else if (!meta.is_empty()) {
		text = JSON::stringify(meta, " ", false);
	}
	if (!text.is_empty() && text != "null") {
		content.push_back(_text_item(text));
	}
	Array images = p_reply.get("images", Array());
	for (const Variant &iv : images) {
		Dictionary im = iv;
		content.push_back(_image_item(im.get("bytes", Vector<uint8_t>()), im.get("mime", "image/png")));
	}
	if (content.is_empty()) {
		content.push_back(_text_item("done"));
	}
	String summary = text.is_empty() ? String("done") : text;
	if (!images.is_empty()) {
		summary = vformat("[%d picture%s] ", images.size(), images.size() > 1 ? "s" : "") + summary;
	}
	_finish(p_job, content, false, summary);
}

// ------------------------------------------------------------------------------------------------------------------
// Editor tools

Node *AgentMCPServer::_edited_node(const String &p_path, String &r_error) const {
	Node *root = EditorInterface::get_singleton()->get_edited_scene_root();
	if (!root) {
		r_error = "no scene is open in the editor (scene_open)";
		return nullptr;
	}
	if (p_path.is_empty() || p_path == "." || p_path == String(root->get_name())) {
		return root;
	}
	String path = p_path;
	if (path.begins_with(String(root->get_name()) + "/")) {
		path = path.substr(String(root->get_name()).length() + 1);
	}
	Node *n = root->get_node_or_null(NodePath(path));
	if (!n) {
		r_error = "no node " + p_path + " in " + root->get_scene_file_path() + " (paths from the scene root)";
	}
	return n;
}

void AgentMCPServer::_select(Node *p_node) const {
	if (!p_node) {
		return;
	}
	EditorSelection *sel = EditorInterface::get_singleton()->get_selection();
	sel->clear();
	sel->add_node(p_node);
	EditorInterface::get_singleton()->edit_node(p_node);
}

Dictionary AgentMCPServer::_editor_state() const {
	Dictionary d;
	d["project"] = ProjectSettings::get_singleton()->get_resource_path();
	Node *root = EditorInterface::get_singleton()->get_edited_scene_root();
	d["edited_scene"] = root ? root->get_scene_file_path() : String();
	d["open_scenes"] = EditorInterface::get_singleton()->get_open_scenes();
	d["unsaved_scenes"] = EditorInterface::get_singleton()->get_unsaved_scenes();
	Array sel;
	for (Node *n : EditorInterface::get_singleton()->get_selection()->get_top_selected_node_list()) {
		sel.push_back(root ? String(root->get_path_to(n)) : String(n->get_name()));
	}
	d["selection"] = sel;
	d["main_scene"] = GLOBAL_GET("application/run/main_scene");
	d["instances"] = _instances_json();
	Array agents;
	for (const KeyValue<String, Session> &kv : sessions) {
		agents.push_back(_agent_name(kv.key) + " (" + kv.value.client + ", " + itos(kv.value.calls) + " calls)");
	}
	d["agents"] = agents;
	d["mcp"] = url;
	d["editor_log_cursor"] = (int64_t)AgentBridge::get_singleton()->get_log_cursor();
	d["engine"] = GODOT_VERSION_FULL_BUILD;
	return d;
}

static void _collect_scenes(EditorFileSystemDirectory *p_dir, const String &p_under, const String &p_filter, Array &r_out) {
	if (!p_dir || r_out.size() >= 1000) {
		return;
	}
	for (int i = 0; i < p_dir->get_file_count(); i++) {
		String f = p_dir->get_file_path(i);
		String ext = f.get_extension().to_lower();
		if ((ext == "tscn" || ext == "scn") && f.begins_with(p_under) && (p_filter.is_empty() || f.containsn(p_filter))) {
			r_out.push_back(f);
		}
	}
	for (int i = 0; i < p_dir->get_subdir_count(); i++) {
		_collect_scenes(p_dir->get_subdir(i), p_under, p_filter, r_out);
	}
}

Array AgentMCPServer::_scene_files(const String &p_dir, const String &p_filter) const {
	Array out;
	String under = p_dir.is_empty() ? String("res://") : p_dir;
	if (!under.begins_with("res://")) {
		under = "res://" + under;
	}
	_collect_scenes(EditorFileSystem::get_singleton()->get_filesystem(), under, p_filter, out);
	return out;
}

bool AgentMCPServer::_editor_tool(Job &p_job, String &r_error) {
	// (the query / mutate tools: one tool, an op)
	String t = p_job.tool;
	String op = p_job.args.get("op", "");
	if (t == "scene" || t == "node" || t == "fs") {
		if (op.is_empty()) {
			r_error = "say the op";
			return true;
		}
		t = (t == "node" && op == "tree") ? String("scene_tree") : t + "_" + op;
	}
	const Dictionary &a = p_job.args;
	const int id = p_job.id;
	EditorInterface *ei = EditorInterface::get_singleton();
	EditorUndoRedoManager *ur = EditorUndoRedoManager::get_singleton();

	if (t == "agent_hello" || t == "editor_state") {
		_finish_json(id, _editor_state());
	} else if (t == "scene_list") {
		_finish_json(id, _scene_files(a.get("dir", ""), a.get("filter", "")));
	} else if (t == "scene_open") {
		String path = a.get("path", "");
		if (!path.begins_with("res://")) {
			path = "res://" + path;
		}
		if (!ResourceLoader::exists(path)) {
			r_error = "no scene " + path;
			return true;
		}
		ei->open_scene_from_path(path);
		Node *root = ei->get_edited_scene_root();
		Dictionary d;
		d["edited_scene"] = root ? root->get_scene_file_path() : String();
		d["tree"] = root ? AgentBridge::describe_tree(root, 1, 80, false) : String();
		_finish_json(id, d);
	} else if (t == "scene_save") {
		if (!ei->get_edited_scene_root()) {
			r_error = "no scene open";
			return true;
		}
		String path = a.get("path", "");
		if (!path.is_empty()) {
			ei->save_scene_as(path);
			_finish_text(id, "saved as " + path);
		} else {
			Error e = ei->save_scene();
			if (e != OK) {
				r_error = vformat("save failed (%s)", error_names[e]);
				return true;
			}
			_finish_text(id, "saved " + ei->get_edited_scene_root()->get_scene_file_path());
		}
	} else if (t == "scene_tree") {
		Node *n = _edited_node(a.get("path", ""), r_error);
		if (!n) {
			return true;
		}
		_finish_text(id, AgentBridge::describe_tree(n, a.get("depth", 3), a.get("max_lines", 300), a.get("props_in_tree", false)));
	} else if (t == "node_get") {
		Node *n = _edited_node(a.get("path", ""), r_error);
		if (!n) {
			return true;
		}
		_select(n);
		Dictionary d;
		d["class"] = n->get_class();
		d["values"] = AgentBridge::get_props(n, a.get("props", Array()));
		_finish_json(id, d);
	} else if (t == "node_set") {
		Node *n = _edited_node(a.get("path", ""), r_error);
		if (!n) {
			return true;
		}
		Dictionary props = a.get("props", Dictionary());
		if (props.is_empty()) {
			r_error = "props: {name: value}";
			return true;
		}
		ur->create_action("Agent " + _agent_name(p_job.session) + ": set " + String(", ").join(Variant(props.keys())) + " on " + String(n->get_name()));
		Array names;
		String bad;
		for (const KeyValue<Variant, Variant> &kv : props) {
			String name = kv.key;
			NodePath np = NodePath(name).get_as_property_path();
			bool valid = false;
			Variant cur = n->get_indexed(np.get_subnames(), &valid);
			if (!valid) {
				bad += name + " ";
				continue;
			}
			Variant v = AgentBridge::parse_value(kv.value, cur);
			ur->add_do_method(n, "set_indexed", np, v);
			ur->add_undo_method(n, "set_indexed", np, cur);
			names.push_back(name);
		}
		ur->commit_action();
		_select(n);
		Dictionary d;
		d["values"] = AgentBridge::get_props(n, names);
		if (!bad.is_empty()) {
			d["unknown"] = bad.strip_edges();
		}
		_finish_json(id, d);
	} else if (t == "node_add") {
		Node *root = ei->get_edited_scene_root();
		Node *parent = _edited_node(a.has("parent") ? String(a["parent"]) : String(a.get("path", "")), r_error);
		if (!parent) {
			return true;
		}
		Node *n = nullptr;
		String scene = a.get("scene", "");
		String type = a.get("type", "");
		if (!scene.is_empty()) {
			Ref<PackedScene> ps = ResourceLoader::load(scene);
			if (ps.is_null()) {
				r_error = "no scene " + scene;
				return true;
			}
			n = ps->instantiate(PackedScene::GEN_EDIT_STATE_INSTANCE);
			if (n) {
				n->set_scene_file_path(ProjectSettings::get_singleton()->localize_path(scene));
			}
		} else if (!type.is_empty()) {
			if (ClassDB::class_exists(type) && ClassDB::can_instantiate(type) && ClassDB::is_parent_class(type, "Node")) {
				n = Object::cast_to<Node>(ClassDB::instantiate(type));
			} else if (ScriptServer::is_global_class(type)) {
				Ref<Script> s = ResourceLoader::load(ScriptServer::get_global_class_path(type));
				StringName base = ScriptServer::get_global_class_native_base(type);
				if (s.is_valid() && ClassDB::is_parent_class(base, "Node")) {
					n = Object::cast_to<Node>(ClassDB::instantiate(base));
					if (n) {
						n->set_script(s);
					}
				}
			}
		}
		if (!n) {
			r_error = "give a Node class in `type` or a scene in `scene` (" + type + scene + " can't be made)";
			return true;
		}
		if (a.has("name")) {
			n->set_name(String(a["name"]));
		} else {
			n->set_name(scene.is_empty() ? type : scene.get_file().get_basename());
		}
		Dictionary props = a.get("props", Dictionary());
		for (const KeyValue<Variant, Variant> &kv : props) {
			NodePath np = NodePath(String(kv.key)).get_as_property_path();
			Variant cur = n->get_indexed(np.get_subnames());
			n->set_indexed(np.get_subnames(), AgentBridge::parse_value(kv.value, cur));
		}
		ur->create_action("Agent " + _agent_name(p_job.session) + ": add " + String(n->get_name()));
		ur->add_do_method(parent, "add_child", n, true);
		ur->add_do_method(n, "set_owner", root);
		ur->add_do_reference(n);
		ur->add_undo_method(parent, "remove_child", n);
		ur->commit_action();
		_select(n);
		Dictionary d;
		d["added"] = String(root->get_path_to(n));
		d["class"] = n->get_class();
		_finish_json(id, d);
	} else if (t == "node_remove") {
		Node *root = ei->get_edited_scene_root();
		Node *n = _edited_node(a.get("path", ""), r_error);
		if (!n) {
			return true;
		}
		if (n == root) {
			r_error = "won't remove the scene's root";
			return true;
		}
		Node *parent = n->get_parent();
		int idx = n->get_index();
		ei->get_selection()->clear();
		ur->create_action("Agent " + _agent_name(p_job.session) + ": remove " + String(n->get_name()));
		ur->add_do_method(parent, "remove_child", n);
		ur->add_undo_method(parent, "add_child", n, true);
		ur->add_undo_method(parent, "move_child", n, idx);
		List<Node *> owned;
		owned.push_back(n);
		for (List<Node *>::Element *E = owned.front(); E; E = E->next()) {
			Node *x = E->get();
			if (x->get_owner() == root) {
				ur->add_undo_method(x, "set_owner", root);
			}
			for (int i = 0; i < x->get_child_count(false); i++) {
				owned.push_back(x->get_child(i, false));
			}
		}
		ur->add_undo_reference(n);
		ur->commit_action();
		_finish_text(id, "removed " + String(a.get("path", "")));
	} else if (t == "node_reparent") {
		Node *n = _edited_node(a.get("path", ""), r_error);
		Node *np = n ? _edited_node(a.get("parent", ""), r_error) : nullptr;
		if (!n || !np) {
			return true;
		}
		if (n == np || n->is_ancestor_of(np) || n == ei->get_edited_scene_root()) {
			r_error = "can't move a node under itself (or the root)";
			return true;
		}
		bool keep = a.get("keep_global", true);
		Node *old = n->get_parent();
		int idx = n->get_index();
		ur->create_action("Agent " + _agent_name(p_job.session) + ": reparent " + String(n->get_name()));
		ur->add_do_method(n, "reparent", np, keep);
		ur->add_undo_method(n, "reparent", old, keep);
		ur->add_undo_method(old, "move_child", n, idx);
		ur->commit_action();
		_select(n);
		_finish_text(id, "now " + String(ei->get_edited_scene_root()->get_path_to(n)));
	} else if (t == "node_find") {
		Node *n = _edited_node(a.get("path", ""), r_error);
		if (!n) {
			return true;
		}
		Array found = AgentBridge::find_nodes(n, a.get("name", ""), a.get("type", ""), a.get("group", ""), a.get("max", 200));
		_finish_text(id, found.is_empty() ? String("none") : String("\n").join(Variant(found)));
	} else if (t == "node_select") {
		Node *n = _edited_node(a.get("path", ""), r_error);
		if (!n) {
			return true;
		}
		_select(n);
		_finish_text(id, "selected " + String(ei->get_edited_scene_root()->get_path_to(n)));
	} else if (t == "editor_undo") {
		bool redo = a.get("redo", false);
		bool ok = redo ? ur->redo() : ur->undo();
		_finish_text(id, ok ? (redo ? "redone" : "undone") : "nothing to " + String(redo ? "redo" : "undo"), !ok);
	} else if (t == "editor_screenshot") {
		p_job.wait = "frames";
		p_job.frames = 2;
		p_job.op = "editor_screenshot";
	} else if (t == "editor_log") {
		uint64_t since = uint64_t(int64_t(a.get("since", 0)));
		Dictionary d;
		Array lines = AgentBridge::get_singleton()->get_log(since, a.get("max", 100), a.get("errors_only", false));
		String text;
		for (const Variant &lv : lines) {
			Dictionary l = lv;
			text += (String(l["kind"]) == "out" ? String() : String(l["kind"]) + ": ") + String(l["text"]) + "\n";
		}
		d["cursor"] = (int64_t)AgentBridge::get_singleton()->get_log_cursor();
		_finish_text(id, text + vformat("(cursor %d)", int64_t(d["cursor"])));
	} else if (t == "world") {
		Callable h = AgentBridge::get_singleton()->get_live_handler();
		if (!h.is_valid()) {
			r_error = "no live world in this project (the addon that builds it isn't enabled, or agent_bridge/live_world is off)";
			return true;
		}
		Dictionary wa = a.duplicate();
		wa["_agent"] = _agent_name(p_job.session);
		Variant ret = h.call(wa);
		Object *o = ret.get_validated_object();
		if (o && o->get_class_name() == StringName("GDScriptFunctionState")) {
			p_job.wait = "script";
			p_job.deadline = _now() + uint64_t(double(a.get("timeout", 300.0)) * 1000.0);
			p_job.keep = Vector<Variant>{ ret };
			o->connect("completed", callable_mp(this, &AgentMCPServer::_script_done).bind(id), Object::CONNECT_ONE_SHOT);
			return true;
		}
		_finish_json(id, AgentBridge::to_json(ret));
	} else if (t == "editor_script") {
		Object *so = ClassDB::instantiate("GDScript");
		Ref<Script> script = Object::cast_to<Script>(so);
		if (script.is_null()) {
			r_error = "no GDScript";
			return true;
		}
		uint64_t from = AgentBridge::get_singleton()->get_log_cursor();
		Vector<String> vars = { "editor", "scene", "undo", "fs" };
		script->set_source_code(AgentBridge::eval_source(a.get("code", ""), vars));
		if (script->reload() != OK) {
			r_error = "the code doesn't parse";
			for (const Variant &e : AgentBridge::get_singleton()->get_log(from, 6, true)) {
				r_error += "\n" + String(Dictionary(e).get("text", ""));
			}
			return true;
		}
		Ref<RefCounted> inst;
		inst.instantiate();
		inst->set_script(script);
		inst->set("editor", ei);
		inst->set("scene", ei->get_edited_scene_root());
		inst->set("undo", ur);
		inst->set("fs", EditorFileSystem::get_singleton());
		Callable::CallError ce;
		Variant ret = inst->callp("run", nullptr, 0, ce);
		Object *o = ret.get_validated_object();
		if (o && o->get_class_name() == StringName("GDScriptFunctionState")) {
			p_job.wait = "script";
			p_job.deadline = _now() + uint64_t(double(a.get("timeout", 120.0)) * 1000.0);
			p_job.keep = Vector<Variant>{ ret, Variant(inst) };
			o->connect("completed", callable_mp(this, &AgentMCPServer::_script_done).bind(id), Object::CONNECT_ONE_SHOT);
			return true;
		}
		String errs;
		for (const Variant &e : AgentBridge::get_singleton()->get_log(from, 8, true)) {
			errs += "\n" + String(Dictionary(e).get("text", ""));
		}
		if (ce.error != Callable::CallError::CALL_OK || !errs.is_empty()) {
			r_error = "error running the code" + errs;
			return true;
		}
		_finish_json(id, AgentBridge::to_json(ret));
	} else if (t == "fs_scan") {
		EditorFileSystem::get_singleton()->scan_changes();
		p_job.wait = "scan";
		p_job.frames = 3;
		p_job.deadline = _now() + 600000;
	} else if (t == "fs_reimport") {
		Vector<String> paths = _split_args(a.get("paths", Array()));
		if (paths.is_empty()) {
			r_error = "paths: [res://...]";
			return true;
		}
		EditorFileSystem::get_singleton()->reimport_files(paths);
		_finish_text(id, vformat("reimported %d file(s)", paths.size()));
	} else {
		r_error = "unknown editor tool " + t;
	}
	return true;
}

// ------------------------------------------------------------------------------------------------------------------
// Play: game instances

String AgentMCPServer::_claim_lock(ProcessID p_pid, String &r_owners) {
	// AGENT_BRIDGE_LOCKS: lock files (';'-separated) of a machine-wide run limit, one claimed per game (a file holding
	// "... pid=<n>" whose process is gone counts as free)
	String env = OS::get_singleton()->get_environment("AGENT_BRIDGE_LOCKS");
	if (env.is_empty()) {
		return "-";
	}
	for (const String &p : env.split(";", false)) {
		String path = p.strip_edges();
		if (FileAccess::exists(path)) {
			String owner = FileAccess::get_file_as_string(path).strip_edges();
			int at = owner.find(" pid=");
			if (at >= 0) {
				ProcessID op = owner.substr(at + 5).get_slice(" ", 0).to_int();
				if (op > 0 && !agent_process_alive(op)) { // (OS::is_process_running knows only what this editor started)
					DirAccess::remove_absolute(path); // (its holder is dead)
				}
			}
		}
		if (FileAccess::exists(path)) {
			r_owners += path.get_file() + ": " + FileAccess::get_file_as_string(path).strip_edges() + "; ";
			continue;
		}
		Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
		if (f.is_null()) {
			continue;
		}
		String mine = vformat("agent-editor-game %s pid=%d\n", Time::get_singleton()->get_datetime_string_from_system(), (int64_t)p_pid);
		f->store_string(mine);
		f.unref();
		if (FileAccess::get_file_as_string(path) == mine) {
			return path;
		}
	}
	return String();
}

AgentMCPServer::Instance *AgentMCPServer::_instance(int p_id) {
	for (Instance &i : instances) {
		if (i.id == p_id) {
			return &i;
		}
	}
	return nullptr;
}

AgentMCPServer::Instance *AgentMCPServer::_instance_by_dbg(int p_dbg) {
	for (Instance &i : instances) {
		if (i.alive && i.dbg == p_dbg) {
			return &i;
		}
	}
	return nullptr;
}

AgentMCPServer::Instance *AgentMCPServer::_pick_instance(const Job &p_job, String &r_error) {
	if (p_job.args.has("instance")) {
		Instance *i = _instance(p_job.args["instance"]);
		if (String(p_job.args["instance"]) == "live") {
			for (Instance &k : instances) {
				i = k.live && k.alive ? &k : i;
			}
		}
		if (!i) {
			r_error = "no instance " + String(p_job.args["instance"]) + " (instances)";
		} else if (!i->alive || i->dbg < 0) {
			r_error = vformat("instance %d isn't connected (%s)", i->id, i->alive ? "starting" : i->end_reason);
			return nullptr;
		}
		return i;
	}
	Instance *best = nullptr;
	for (Instance &i : instances) {
		if (i.alive && i.dbg >= 0 && _owns(p_job.session, i)) {
			best = &i;
		}
	}
	// (none of its own: the live world if it's up, else whatever game runs)
	for (Instance &i : instances) {
		if (!best && i.alive && i.live) {
			best = &i;
		}
	}
	if (!best) {
		for (Instance &i : instances) {
			if (i.alive && i.dbg >= 0) {
				best = &i;
			}
		}
	}
	if (!best) {
		r_error = "nothing is running: `world` op start builds the live world in the editor (looking, placing, trying), play starts a game (playing, measuring)";
	}
	return best;
}

Array AgentMCPServer::_instances_json() const {
	Array a;
	for (const Instance &i : instances) {
		Dictionary d;
		d["instance"] = i.id;
		d["pid"] = (int64_t)i.pid;
		d["agent"] = i.agent;
		d["scene"] = i.scene;
		d["args"] = i.args_text;
		d["live"] = i.live;
		d["state"] = i.alive ? (i.dbg >= 0 ? String("running") : String("starting")) : "ended: " + i.end_reason;
		d["seconds"] = int((_now() - i.started) / 1000);
		d["script_errors"] = i.script_errors;
		if (!i.last_error.is_empty()) {
			d["last_error"] = _brief(i.last_error, 300);
		}
		d["commands"] = i.commands.size();
		a.push_back(d);
	}
	return a;
}

void AgentMCPServer::_end_instance(Instance &p_inst, const String &p_reason, bool p_kill) {
	if (!p_inst.alive) {
		return;
	}
	p_inst.alive = false;
	p_inst.end_reason = p_reason;
	if (p_kill && p_inst.pid > 0 && OS::get_singleton()->is_process_running(p_inst.pid)) {
		OS::get_singleton()->kill(p_inst.pid);
	}
	if (!p_inst.lock_file.is_empty() && p_inst.lock_file != "-" && FileAccess::exists(p_inst.lock_file)) {
		String owner = FileAccess::get_file_as_string(p_inst.lock_file);
		if (owner.begins_with("agent-editor-game")) {
			DirAccess::remove_absolute(p_inst.lock_file);
		}
	}
	p_inst.lock_file = "";
	// calls waiting on it answered now
	Vector<int> waiting;
	for (const KeyValue<int, Job> &kv : jobs) {
		if (kv.value.instance == p_inst.id && (kv.value.wait == "game" || kv.value.wait == "hello")) {
			waiting.push_back(kv.key);
		}
	}
	for (int j : waiting) {
		_finish_text(j, vformat("game instance %d ended: %s%s", p_inst.id, p_reason, p_inst.last_error.is_empty() ? String() : "\nlast error: " + p_inst.last_error), true);
	}
}

void AgentMCPServer::_instances_tick() {
	const uint64_t now = _now();
	// (the last few ended ones kept listed)
	int ended = 0;
	for (int i = instances.size() - 1; i >= 0; i--) {
		if (!instances[i].alive && ++ended > 8) {
			instances.remove_at(i);
		}
	}
	for (int k = 0; k < instances.size(); k++) {
		Instance &i = instances.write[k];
		if (!i.alive) {
			continue;
		}
		if (i.live) {
			continue;
		}
		if (i.pid > 0 && !OS::get_singleton()->is_process_running(i.pid)) {
			int code = OS::get_singleton()->get_process_exit_code(i.pid);
			_end_instance(i, code == 0 ? String("exited") : vformat("exited with code %d (a crash?)", code), false);
			continue;
		}
		if (i.max_ms > 0 && now - i.started > i.max_ms) {
			_end_instance(i, "its time cap", true);
			continue;
		}
		if (i.dbg >= 0) {
			ScriptEditorDebugger *d = EditorDebuggerNode::get_singleton()->get_debugger(i.dbg);
			if (!d || !d->is_session_active()) {
				i.dbg = -1;
				if (!i.spawned) {
					_end_instance(i, "the debugger closed", false);
				}
			}
		}
	}
}

bool AgentMCPServer::_play_tool(Job &p_job, String &r_error) {
	const String &t = p_job.tool;
	const Dictionary &a = p_job.args;
	const int id = p_job.id;
	if (t == "instances") {
		Array all = _instances_json();
		Array shown;
		int ended = 0;
		for (int k = all.size() - 1; k >= 0; k--) { // (what runs, and the last few that ended)
			Dictionary d = all[k];
			if (bool(a.get("all", false)) || d["state"] == Variant("running") || d["state"] == Variant("starting") || ended++ < 3) {
				shown.push_front(d);
			}
		}
		_finish_json(id, shown);
		return true;
	}
	if (t == "stop") {
		int n = 0;
		for (int k = 0; k < instances.size(); k++) {
			Instance &i = instances.write[k];
			if (!i.alive) {
				continue;
			}
			bool pick = bool(a.get("all", false)) || (a.has("instance") ? int(a["instance"]) == i.id : !i.live && _owns(p_job.session, i));
			if (pick) {
				_end_instance(i, "stopped by " + _agent_name(p_job.session), true);
				n++;
			}
		}
		_finish_text(id, vformat("stopped %d instance(s)", n));
		return true;
	}
	// play
	EditorDebuggerNode *dn = EditorDebuggerNode::get_singleton();
	dn->set_keep_open(true);
	String uri = dn->get_server_uri();
	if (uri.is_empty()) {
		dn->start();
		uri = dn->get_server_uri();
	}
	if (uri.is_empty()) {
		r_error = "the editor's debugger server won't start";
		return true;
	}
	String owners;
	String lock = _claim_lock(OS::get_singleton()->get_process_id(), owners);
	if (lock.is_empty() && !bool(a.get("force", false))) {
		r_error = "no free run slot (machine limit; AGENT_BRIDGE_LOCKS): " + owners + " stop a game or wait (force: true overrides)";
		return true;
	}
	List<String> args;
	for (const String &s : Main::get_forwardable_cli_arguments(Main::CLI_SCOPE_PROJECT)) {
		args.push_back(s);
	}
	args.push_back("--path");
	args.push_back(ProjectSettings::get_singleton()->get_resource_path());
	args.push_back("--remote-debug");
	args.push_back(uri);
	args.push_back("--editor-pid");
	args.push_back(itos(OS::get_singleton()->get_process_id()));
	args.push_back("--ignore-error-breaks"); // (a script error is reported, not a break: it would hold the game, every call hanging)
	if (!bool(a.get("audio", false))) {
		args.push_back("--audio-driver");
		args.push_back("Dummy");
	}
	for (const String &f : _split_args(a.get("flags", Array()))) {
		args.push_back(f);
	}
	String scene = a.get("scene", "main");
	String scene_shown = scene;
	if (scene == "current") {
		Node *root = EditorInterface::get_singleton()->get_edited_scene_root();
		if (!root || root->get_scene_file_path().is_empty()) {
			r_error = "no saved scene is open to play";
			if (lock != "-" && !lock.is_empty()) {
				DirAccess::remove_absolute(lock);
			}
			return true;
		}
		scene = root->get_scene_file_path();
		scene_shown = scene;
	}
	if (scene != "main") {
		args.push_back("--scene");
		args.push_back(scene);
	} else {
		scene_shown = GLOBAL_GET("application/run/main_scene");
	}
	Vector<String> sw = _split_args(a.get("switches", Array()));
	// (the project's switches for its main scene played by an agent, a quick boot say; full: without them)
	if (!bool(a.get("full", false)) && (scene == "main" || scene_shown == String(GLOBAL_GET("application/run/main_scene")))) {
		Vector<String> quick = _split_args(GLOBAL_GET("agent_bridge/main_switches"));
		quick.append_array(sw);
		sw = quick;
	}
	if (!sw.is_empty()) {
		args.push_back("--");
		for (const String &s : sw) {
			args.push_back(s);
		}
	}
	ProcessID pid = 0;
	Error err = OS::get_singleton()->create_instance(args, &pid);
	if (err != OK || pid == 0) {
		if (lock != "-" && !lock.is_empty()) {
			DirAccess::remove_absolute(lock);
		}
		r_error = vformat("couldn't start the game (%s)", error_names[err]);
		return true;
	}
	Instance inst;
	inst.id = next_instance++;
	inst.pid = pid;
	inst.owner = p_job.session;
	inst.agent = _agent_name(p_job.session);
	inst.scene = scene_shown;
	inst.args_text = String(" ").join(sw);
	inst.started = _now();
	inst.max_ms = uint64_t(double(a.get("max_seconds", 1800.0)) * 1000.0);
	inst.spawned = true;
	inst.kill_on_error = a.get("kill_on_script_error", false);
	inst.lock_file = lock;
	if (lock != "-" && !lock.is_empty()) {
		Ref<FileAccess> f = FileAccess::open(lock, FileAccess::WRITE);
		if (f.is_valid()) {
			f->store_string(vformat("agent-editor-game %d %s %s pid=%d\n", inst.id, inst.agent, Time::get_singleton()->get_datetime_string_from_system(), (int64_t)pid));
		}
	}
	instances.push_back(inst);
	_update_dock();
	if (bool(a.get("wait", true))) {
		p_job.wait = "hello";
		p_job.instance = inst.id;
		p_job.deadline = _now() + uint64_t(double(a.get("wait_seconds", 300.0)) * 1000.0);
		return true;
	}
	Dictionary d;
	d["instance"] = inst.id;
	d["pid"] = (int64_t)pid;
	d["state"] = "starting";
	_finish_json(id, d);
	return true;
}

// ------------------------------------------------------------------------------------------------------------------
// Game tools

bool AgentMCPServer::_game_send(Job &p_job, Instance &p_inst, const String &p_op, const Dictionary &p_args, String &r_error) {
	ScriptEditorDebugger *d = p_inst.live ? nullptr : EditorDebuggerNode::get_singleton()->get_debugger(p_inst.dbg);
	if (!p_inst.live && (!d || !d->is_session_active())) {
		r_error = vformat("instance %d's debugger session is gone", p_inst.id);
		return false;
	}
	int req = next_req++;
	req_job[req] = p_job.id;
	p_job.wait = "game";
	p_job.op = p_op;
	p_job.instance = p_inst.id;
	double timeout = p_job.args.get("timeout", 120.0);
	if (p_op == "record") {
		timeout = MAX(timeout, double(p_job.args.get("seconds", 3.0)) * 8.0 + 60.0);
	} else if (p_op == "monitors") {
		timeout = MAX(timeout, double(p_job.args.get("frames", 0)) / 5.0 + 60.0);
	} else if (p_op == "command" || p_op == "eval") {
		timeout = MAX(timeout, 600.0);
	}
	p_job.deadline = _now() + uint64_t(timeout * 1000.0);
	if (p_inst.live) {
		// (which agent is asking: the live world is shared, each has its own seat in it)
		Dictionary la = p_args.duplicate();
		la["_agent"] = _agent_name(p_job.session);
		if (la.has("args")) {
			Dictionary ca = Dictionary(la["args"]).duplicate();
			ca["_agent"] = la["_agent"];
			la["args"] = ca;
		}
		// (answered from here: deferred, so the job is settled before a reply can arrive)
		callable_mp(AgentBridge::get_singleton(), &AgentBridge::live_request).call_deferred(req, p_op, la);
		return true;
	}
	Array msg;
	msg.push_back(req);
	msg.push_back(p_op);
	msg.push_back(p_args);
	d->send_message("agent:req", msg);
	return true;
}

bool AgentMCPServer::_game_tool(Job &p_job, const ToolDef &p_def, String &r_error) {
	Instance *inst = _pick_instance(p_job, r_error);
	if (!inst) {
		return true;
	}
	Dictionary a = p_job.args.duplicate();
	a.erase("instance");
	a.erase("timeout");
	if (p_def.kind == KIND_COMMAND) {
		Dictionary c;
		c["name"] = p_def.op;
		c["args"] = a;
		_game_send(p_job, *inst, "command", c, r_error);
		return true;
	}
	if (inst->live && (p_def.op == "pause" || p_def.op == "step")) {
		r_error = "the live world isn't paused by this: cmd_pause / cmd_time";
		return true;
	}
	ScriptEditorDebugger *d = inst->live ? nullptr : EditorDebuggerNode::get_singleton()->get_debugger(inst->dbg);
	if (p_def.op == "pause") {
		bool on = a.get("on", true);
		Array m;
		m.push_back(on);
		d->send_message("scene:suspend_changed", m);
		_finish_text(p_job.id, on ? "suspended" : "resumed");
		return true;
	}
	if (p_def.op == "step") {
		d->send_message("scene:next_frame", Array());
		if (bool(a.get("shot", false))) {
			a["frames"] = 1;
			_game_send(p_job, *inst, "screenshot", a, r_error);
		} else {
			_finish_text(p_job.id, "stepped one frame");
		}
		return true;
	}
	String op = p_def.op;
	if (op == "node") {
		op = a.get("op", "");
		a.erase("op");
		if (!(op == "tree" || op == "find" || op == "get" || op == "set" || op == "call")) {
			r_error = "op: tree | find | get | set | call";
			return true;
		}
	} else if (op == "command" && String(a.get("name", "")).is_empty()) {
		op = "commands";
	}
	_game_send(p_job, *inst, op, a, r_error);
	return true;
}

// The live world's messages (AgentBridge::_send in this process): as a game's, with a session number of its own.
static constexpr int LIVE_SESSION = 1000;

void AgentMCPServer::_on_live_message(const String &p_message, const Array &p_data) {
	on_debugger_message(p_message, p_data, LIVE_SESSION);
}

void AgentMCPServer::on_debugger_message(const String &p_message, const Array &p_data, int p_session) {
	if (p_message == "agent:reply") {
		if (p_data.size() < 2) {
			return;
		}
		int req = p_data[0];
		if (!req_job.has(req)) {
			return;
		}
		int job = req_job[req];
		req_job.erase(req);
		_finish_game(job, p_data[1]);
	} else if (p_message == "agent:hello") {
		Dictionary info = p_data.size() > 0 ? Dictionary(p_data[0]) : Dictionary();
		ProcessID pid = int64_t(info.get("pid", 0));
		Instance *inst = nullptr;
		for (Instance &i : instances) {
			if (i.alive && i.pid == pid) {
				inst = &i;
			}
		}
		if (!inst) {
			Instance ni;
			ni.id = next_instance++;
			ni.pid = pid;
			ni.live = p_session == LIVE_SESSION;
			ni.agent = ni.live ? "(the live world)" : "(the editor's Play)";
			ni.started = _now();
			ni.scene = info.get("scene", "");
			ni.args_text = String(" ").join(Variant(info.get("switches", PackedStringArray())));
			instances.push_back(ni);
			inst = &instances.write[instances.size() - 1];
		}
		inst->dbg = p_session;
		inst->commands = info.get("commands", Array());
		if (!String(info.get("scene", "")).is_empty()) {
			inst->scene = info["scene"];
		}
		if (!inst->commands.is_empty() && JSON::stringify(inst->commands) != JSON::stringify(cached_commands)) {
			cached_commands = inst->commands;
			_save_cached_commands();
			_build_tools();
		}
		// a play waiting for it answered
		Vector<int> waiting;
		for (const KeyValue<int, Job> &kv : jobs) {
			if (kv.value.wait == "hello" && kv.value.instance == inst->id) {
				waiting.push_back(kv.key);
			}
		}
		for (int j : waiting) {
			Dictionary d = info;
			PackedStringArray names; // (the project's commands by name: their tools carry the rest)
			for (const Variant &c : inst->commands) {
				names.push_back("cmd_" + String(Dictionary(c).get("name", "")));
			}
			d["commands"] = String(" ").join(names);
			d["instance"] = inst->id;
			d["note"] = "game_* tools reach it now (instance optional: your latest is the default)";
			_finish_json(j, AgentBridge::to_json(d));
		}
		_update_dock();
	} else if (p_message == "agent:bye") {
		if (Instance *inst = _instance_by_dbg(p_session)) {
			_end_instance(*inst, "stopped", false);
		}
	} else if (p_message == "agent:commands") {
		Instance *inst = _instance_by_dbg(p_session);
		Array cmds = p_data.size() > 0 ? Array(p_data[0]) : Array();
		if (inst) {
			inst->commands = cmds;
		}
		if (!cmds.is_empty() && JSON::stringify(cmds) != JSON::stringify(cached_commands)) {
			cached_commands = cmds;
			_save_cached_commands();
			_build_tools();
		}
	} else if (p_message == "agent:event") {
		Instance *inst = _instance_by_dbg(p_session);
		Dictionary d = p_data.size() > 0 ? Dictionary(p_data[0]) : Dictionary();
		if (inst && String(d.get("kind", "")) == "script_error") {
			PackedStringArray lines = d.get("lines", PackedStringArray());
			inst->script_errors += lines.size();
			if (!lines.is_empty()) {
				inst->last_error = lines[lines.size() - 1];
			}
			if (inst->kill_on_error && inst->spawned) {
				_end_instance(*inst, "killed on a script error", true);
			}
		}
	}
}

void AgentMCPServer::_jobs_tick() {
	const uint64_t now = _now();
	Vector<int> ids;
	for (const KeyValue<int, Job> &kv : jobs) {
		ids.push_back(kv.key);
	}
	for (int id : ids) {
		Job *j = jobs.getptr(id);
		if (!j || j->wait.is_empty()) {
			continue;
		}
		if (now > j->deadline) {
			String what = j->wait == "hello" ? String("the game's first frame (still loading? see instances; play with wait false and poll)") : String("the answer (a call runs at the game's next frame: stopped at a debugger break, or in a long load or script? see instances and the editor's debugger). It isn't taken back: it may still run once frames come");
			_finish_text(id, vformat("timed out after %d s waiting for %s", int((now - j->t0) / 1000), what), true);
			continue;
		}
		if (now - j->t0 > STREAM_AFTER_MS) {
			_stream_wait(j->conn);
		}
		if (j->wait == "frames") {
			if (--j->frames > 0) {
				continue;
			}
			if (j->op == "editor_screenshot") {
				String target = j->args.get("target", "window");
				Viewport *vp = EditorNode::get_singleton()->get_tree()->get_root();
				if (target == "3d") {
					vp = EditorInterface::get_singleton()->get_editor_viewport_3d(0);
				} else if (target == "2d") {
					vp = EditorInterface::get_singleton()->get_editor_viewport_2d();
				}
				Ref<Image> img = vp ? vp->get_texture()->get_image() : Ref<Image>();
				if (img.is_null()) {
					_finish_text(id, "no picture (the editor window minimised?)", true);
					continue;
				}
				Dictionary r;
				r["size"] = AgentBridge::to_json(img->get_size());
				String save = j->args.get("save", "");
				if (!save.is_empty()) {
					String path = AgentBridge::save_path(save);
					DirAccess::make_dir_recursive_absolute(path.get_base_dir());
					Ref<Image> full = AgentBridge::image_fit(img, 0);
					Error serr = full->save_png(path);
					r[serr == OK ? "saved" : "save_error"] = serr == OK ? path : vformat("%s: %s", path, error_names[serr]);
				}
				Ref<Image> fit = AgentBridge::image_fit(img, int(j->args.get("width", 1600)));
				Dictionary p = AgentBridge::image_payload(fit, "png", 8 * 1024 * 1024);
				Array content;
				content.push_back(_text_item(_json(r)));
				content.push_back(_image_item(p["bytes"], p["mime"]));
				_finish(id, content, false, "[picture] " + _json(r));
			}
		} else if (j->wait == "scan") {
			if (--j->frames > 0 || EditorFileSystem::get_singleton()->is_scanning()) {
				continue;
			}
			_finish_text(id, "scanned");
		}
	}
}

void AgentMCPServer::_update_dock() {
	if (!dock) {
		return;
	}
	int alive = 0;
	Array rows;
	for (const Instance &i : instances) {
		if (i.alive) {
			alive++;
		}
		Array r;
		r.push_back(itos(i.id));
		r.push_back(i.agent);
		r.push_back(i.scene.get_file() + (i.args_text.is_empty() ? String() : " -- " + i.args_text));
		r.push_back(itos(i.pid));
		r.push_back(i.alive ? (i.dbg >= 0 ? vformat("running %d s", int((_now() - i.started) / 1000)) : String("starting")) : "ended: " + i.end_reason);
		r.push_back(i.script_errors > 0 ? vformat("%d script errors: %s", i.script_errors, _brief(i.last_error, 200)) : String());
		rows.push_back(r);
	}
	dock->set_instances(rows);
	Vector<String> names;
	for (const KeyValue<String, Session> &kv : sessions) {
		if (_now() - kv.value.last < 3600000) {
			names.push_back(_agent_name(kv.key));
		}
	}
	dock->set_status(vformat("MCP %s   |   agents: %s   |   games running: %d   |   in flight: %d", url, names.is_empty() ? String("none yet") : String(", ").join(names), alive, jobs.size()));
}

AgentMCPServer::AgentMCPServer() {
	set_name("AgentMCPServer");
	set_process_internal(true);
	dbg_plugin.instantiate();
	dbg_plugin->server = this;
}

AgentMCPServer::~AgentMCPServer() {
	if (dbg_plugin.is_valid()) {
		dbg_plugin->server = nullptr;
	}
}
