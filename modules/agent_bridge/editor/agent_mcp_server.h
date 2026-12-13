/**************************************************************************/
/*  agent_mcp_server.h                                                    */
/**************************************************************************/

#pragma once

// The editor side of the agent editor: an MCP server (streamable HTTP, JSON-RPC 2.0) inside the editor process, on
// 127.0.0.1 only. Editor tools run on the main thread between frames, one call at a time; game tools go to a running
// game over the editor's debugger connection (modules/agent_bridge/agent_bridge.h, the game side) and answer when the
// game replies, so several agents' calls can be in flight at once. Every call shows in the Agents dock.

#include "core/io/stream_peer_tcp.h"
#include "core/io/tcp_server.h"
#include "core/os/os.h"
#include "editor/debugger/editor_debugger_plugin.h"
#include "scene/main/node.h"

class AgentDock;
class AgentMCPServer;

class AgentDebuggerPlugin : public EditorDebuggerPlugin {
	GDCLASS(AgentDebuggerPlugin, EditorDebuggerPlugin);

public:
	AgentMCPServer *server = nullptr;
	virtual bool has_capture(const String &p_capture) const override { return p_capture == "agent"; }
	virtual bool capture(const String &p_message, const Array &p_data, int p_session) override;
};

class AgentMCPServer : public Node {
	GDCLASS(AgentMCPServer, Node);

public:
	enum Kind {
		KIND_EDITOR,
		KIND_PLAY,
		KIND_GAME,
		KIND_COMMAND,
	};
	struct ToolDef {
		String name;
		String description;
		Dictionary schema;
		Kind kind = KIND_EDITOR;
		String op; // (game tools: the game-side op; commands: the command's name)
	};

private:
	Ref<TCPServer> server;
	int port = 24700;
	bool listening = false;
	bool dock_shown = false;
	bool start_attempted = false;
	String url;

	struct Conn {
		int id = 0;
		Ref<StreamPeerTCP> peer;
		Vector<uint8_t> buf;
		bool busy = false;
		bool streaming = false; // (a long call: its answer comes as a server-sent event, see _stream_wait)
		uint64_t last_msec = 0;
	};
	HashMap<int, Conn> conns;
	int next_conn = 1;

	struct Session {
		String id;
		String client;
		String agent;
		uint64_t created = 0;
		uint64_t last = 0;
		int calls = 0;
	};
	HashMap<String, Session> sessions;

	struct Job {
		int id = 0;
		int conn = 0;
		Variant rpc_id;
		String session;
		String tool;
		Dictionary args;
		uint64_t t0 = 0;
		uint64_t deadline = 0;
		int row = 0;
		int instance = 0;
		String wait; // what it waits for: "game", "hello", "frames", "scan", "script"
		int frames = 0;
		String op;
		Vector<Variant> keep; // (an editor script's coroutine and instance: held till it completes, nothing else does)
	};
	HashMap<int, Job> jobs;
	Vector<Variant> released; // (coroutines done: let go at the next tick, not while they emit)
	int next_job = 1;
	int next_req = 1;
	HashMap<int, int> req_job; // game request id -> job

	struct Instance {
		int id = 0;
		ProcessID pid = 0;
		String owner; // session id ("" for a run the user started)
		String agent;
		String scene;
		String args_text;
		uint64_t started = 0;
		uint64_t max_ms = 0;
		int dbg = -1; // debugger session index once the game said hello
		bool alive = true;
		bool live = false; // (the live world: in this process, no debugger)
		bool spawned = false; // (started by this server: it may kill it)
		bool kill_on_error = false;
		int script_errors = 0;
		String last_error;
		String end_reason;
		String lock_file;
		Array commands;
	};
	Vector<Instance> instances;
	int next_instance = 1;
	Array cached_commands;
	uint64_t last_instance_poll = 0;
	bool sleep_tweaked = false;
	void _on_live_message(const String &p_message, const Array &p_data);

	Vector<ToolDef> tools;
	AgentDock *dock = nullptr;
	Ref<AgentDebuggerPlugin> dbg_plugin;

	void _start();
	void _stop();
	void _poll();
	void _poll_conn(Conn &c);
	void _handle_http(Conn &c, const String &p_method, const String &p_path, const HashMap<String, String> &p_headers, const String &p_body);
	void _send_http(int p_conn, int p_status, const String &p_body, const String &p_content_type = "application/json", const HashMap<String, String> &p_extra = HashMap<String, String>());
	void _send_chunk(Conn &c, const String &p_text);
	void _stream_wait(int p_conn);
	void _send_rpc_result(int p_conn, const Variant &p_id, const Variant &p_result, const HashMap<String, String> &p_extra = HashMap<String, String>());
	void _send_rpc_error(int p_conn, const Variant &p_id, int p_code, const String &p_message, int p_http = 200);

	Session &_session(const String &p_id, const String &p_client = String());
	String _agent_name(const String &p_session) const;
	bool _owns(const String &p_session, const Instance &p_instance) const;

	void _build_tools();
	void _add_tool(const String &p_name, Kind p_kind, const String &p_op, const String &p_description, const Array &p_params);
	Array _tools_json() const;
	void _load_cached_commands();
	void _save_cached_commands();

	// tool calls
	void _call_tool(int p_conn, const Variant &p_rpc_id, const String &p_session, const String &p_name, const Dictionary &p_args);
	void _finish(int p_job, const Array &p_content, bool p_error, const String &p_summary);
	void _finish_text(int p_job, const String &p_text, bool p_error = false);
	void _finish_json(int p_job, const Variant &p_data);
	void _finish_game(int p_job, const Dictionary &p_reply);
	void _script_done(const Variant &p_value, int p_job);
	bool _editor_tool(Job &p_job, String &r_error); // true: answered (or pending)
	bool _play_tool(Job &p_job, String &r_error);
	bool _game_tool(Job &p_job, const ToolDef &p_def, String &r_error);
	void _jobs_tick();

	// editor helpers
	Node *_edited_node(const String &p_path, String &r_error) const;
	void _select(Node *p_node) const;
	Dictionary _editor_state() const;
	Array _scene_files(const String &p_dir, const String &p_filter) const;

	// game instances
	Instance *_instance(int p_id);
	Instance *_instance_by_dbg(int p_dbg);
	Instance *_pick_instance(const Job &p_job, String &r_error);
	Array _instances_json() const;
	void _instances_tick();
	void _end_instance(Instance &p_inst, const String &p_reason, bool p_kill);
	bool _game_send(Job &p_job, Instance &p_inst, const String &p_op, const Dictionary &p_args, String &r_error);
	String _claim_lock(ProcessID p_pid, String &r_owners);
	void _update_dock();

protected:
	void _notification(int p_what);

public:
	void set_dock(AgentDock *p_dock) { dock = p_dock; }
	Ref<AgentDebuggerPlugin> get_debugger_plugin() const { return dbg_plugin; }
	void on_debugger_message(const String &p_message, const Array &p_data, int p_session);

	AgentMCPServer();
	~AgentMCPServer();
};
