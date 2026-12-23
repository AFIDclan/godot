/**************************************************************************/
/*  agent_bridge.h                                                        */
/**************************************************************************/

#pragma once

// The game side of the agent editor (docs: modules/agent_bridge/README.md).
//
// In every game run from the editor (the debugger connected: `--remote-debug`), the module registers the debugger
// capture "agent": the editor's MCP server sends "agent:req" [id, op, args] and gets "agent:reply" [id, result] back,
// so screenshots, eval, the tree, properties, the camera, input, monitors... work in any scene with nothing added to
// it. The project adds its own commands through the AgentBridge singleton (register_command), from one script the
// module loads in those runs (project setting agent_bridge/commands_script, default res://dev/agent_commands.gd).
// Outside the editor (an exported game, a plain run) nothing of this runs: the singleton is only a registry.

#include "file_watch.h"

#include "core/error/error_macros.h"
#include "core/input/input_event.h"
#include "core/io/image.h"
#include "core/object/object.h"
#include "core/os/mutex.h"
#include "core/string/print_string.h"
#include "core/templates/hash_map.h"
#include "core/templates/pair.h"
#include "core/variant/typed_array.h"

class Node;
class Viewport;

class AgentBridge : public Object {
	GDCLASS(AgentBridge, Object);

	static inline AgentBridge *singleton = nullptr;

public:
	struct LogLine {
		uint64_t seq = 0;
		uint64_t msec = 0;
		String kind; // "out", "err", "ERROR", "WARNING", "SCRIPT ERROR", "SHADER ERROR"
		String text;
	};

private:
	struct Command {
		String name;
		Callable callable;
		String description;
		Dictionary params;
	};
	HashMap<String, Command> commands;
	Vector<String> command_order;
	bool commands_dirty = false;

	// The log: every print and error of this process, in a ring (thread-safe).
	mutable Mutex log_mutex;
	Vector<LogLine> log_ring;
	int log_head = 0;
	uint64_t log_seq = 0;
	PrintHandlerList print_handler;
	ErrorHandlerList error_handler;
	Vector<String> pending_script_errors; // (errors from project scripts, reported to the editor once a frame)
	static void _print_handler(void *p_this, const String &p_string, bool p_error, bool p_rich);
	static void _error_handler(void *p_this, const char *p_func, const char *p_file, int p_line, const char *p_error, const char *p_errorexp, bool p_editor_notify, ErrorHandlerType p_type);
	void _add_log(const String &p_kind, const String &p_text);

	// The game side (only with the editor's debugger attached).
	bool attached = false;
	// coroutines in flight (a GDScriptFunctionState and the snippet's instance): a C++ caller must hold them, as nothing
	// else does (the signal they await holds a Callable, not a reference), or they are freed before they resume
	HashMap<int, Vector<Variant>> pending_async;
	bool hooked = false;
	struct Task {
		enum Kind {
			WAIT,
			SHOT,
			INPUT,
			MONITORS,
			RECORD,
		};
		Kind kind = WAIT;
		int req = 0;
		int frames_left = 0;
		int after = 0;
		Dictionary args;
		Dictionary result;
		uint64_t log_from = 0;
		Ref<InputEvent> release;
		// monitors
		int frames_total = 0;
		uint64_t last_usec = 0;
		Vector<double> frame_ms, gpu_ms, cpu_ms;
		HashMap<String, double> pass_sum;
		Vector<String> pass_order;
		bool passes = false;
		// record
		String dir;
		int recorded = 0;
		Vector<Ref<Image>> thumbs;
		double fps = 30.0;
		double old_time_scale = 1.0;
		// shot of one camera / one object isolated: what to put back
		Vector<ObjectID> hidden;
		Vector<Pair<ObjectID, uint32_t>> relayered; // (isolate: render layers as they were)
		ObjectID restore_cam;
		ObjectID temp_cam;
	};
	List<Task> tasks;
	ObjectID camera_id; // the override camera
	ObjectID camera_prev_id;
	bool camera_hold = false;
	Vector<ObjectID> hidden_layers;
	bool started = false;

	// The live world (the editor only): the game's world running inside the editor process under a viewport of its own
	// (the project's addon builds it: live_attach). The same ops then act on it, answered through live_sink (the MCP
	// server's) rather than a debugger connection.
	FileWatch file_watch;
	bool live = false;
	ObjectID live_viewport;
	ObjectID live_scene;
	ObjectID live_commands;
	Callable live_sink; // (message, data)
	Callable live_handler; // the addon's: the `world` tool's calls (op, args)
	// Whose turn it is (the addon's: (agent, op, args) -> may it run now). The live world has one camera in the world at
	// a time; a call waits here until its caller's is in.
	Callable live_gate;
	struct Waiting {
		int req = 0;
		String op;
		Dictionary args;
	};
	LocalVector<Waiting> live_queue;
	// The game's calls, run at the next process_frame (see _capture): never in the middle of a script.
	LocalVector<Waiting> game_queue;
	bool draining = false;
	void _drain_game_queue();
	bool _live_turn(const String &p_op, const Dictionary &p_args) const;
	Viewport *_root() const;
	Node *_scene() const;
	void _send(const String &p_message, const Array &p_data);
	Node *_add_commands(Node *p_parent);

	static Error _capture(void *p_user, const String &p_msg, const Array &p_args, bool &r_captured);
	void _handle(int p_req, const String &p_op, const Dictionary &p_args);
	void _reply(int p_req, const Dictionary &p_result, uint64_t p_log_from);
	void _reply_error(int p_req, const String &p_error, uint64_t p_log_from);
	void _game_start();
	void _hook();
	void _on_process_frame();
	void _on_pre_draw();
	void _release_async(int p_req);
	void _async_done(const Variant &p_value, int p_req, uint64_t p_log_from);
	void _send_hello();
	Dictionary _hello_info() const;
	Dictionary _shot(const Dictionary &p_args) const;
	bool _shot_setup(Task &r_task, String &r_error);
	void _shot_restore(Task &p_task);
	void _add_image(Dictionary &r_result, const Ref<Image> &p_image, const Dictionary &p_args) const;
	Node *_node(const String &p_path, String &r_error) const;
	Variant _run_code(const String &p_code, int p_req, uint64_t p_log_from, bool &r_async, String &r_error);
	Dictionary _camera(const Dictionary &p_args, String &r_error);
	void _camera_release();
	void _set_ui_hidden(bool p_hidden);
	Ref<InputEvent> _make_event(const Dictionary &p_args, bool p_pressed, String &r_error) const;
	Dictionary _monitors_now() const;
	void _finish_monitors(Task &p_task);
	void _finish_record(Task &p_task);

protected:
	static void _bind_methods();

public:
	static AgentBridge *get_singleton() { return singleton; }

	void initialize();

	// The project's commands (scripts: AgentBridge.register_command("view", _view, "what it does", {"cam": "x,y,z,yaw,pitch"})).
	// The callable gets one Dictionary (the tool's arguments) and returns anything (a Dictionary, a String...; Image
	// values anywhere in a returned Dictionary come back as pictures); it may await (a coroutine).
	void register_command(const String &p_name, const Callable &p_callable, const String &p_description = String(), const Dictionary &p_params = Dictionary());
	void unregister_command(const String &p_name);
	bool has_command(const String &p_name) const;
	Array get_commands() const;
	bool is_attached() const { return attached; }

	// The live world in the editor (README "The live world"). live_attach: ops go to what runs under this viewport, its
	// scene `p_scene`; live_detach: none. The handler answers the `world` tool (start, stop, state, seats...).
	void live_attach(Node *p_viewport, Node *p_scene);
	void live_detach();
	bool is_live() const { return live; }
	Node *get_live_scene() const;
	Node *current_scene() const { return _scene(); } // the live scene, else the tree's
	void set_live_handler(const Callable &p_handler) { live_handler = p_handler; }
	Callable get_live_handler() const { return live_handler; }
	void set_live_sink(const Callable &p_sink) { live_sink = p_sink; }
	void live_request(int p_req, const String &p_op, const Dictionary &p_args);
	void set_live_gate(const Callable &p_gate) { live_gate = p_gate; }
	// A call still at work over frames (a wait, a recording): the turn isn't given away.
	// The project's files as they are written (res:// paths; "*": can't tell, look for yourself). For a hot reload.
	bool watch_files();
	PackedStringArray take_changed_files();
	Array live_objects(const String &p_class);
	void release_camera() { _camera_release(); } // (game_camera's override let go: another takes the turn)
	bool is_live_busy() const { return live && !tasks.is_empty(); }
	// What OS.get_cmdline_user_args() answers from now on: the switches of the world about to be built.
	void set_user_args(const PackedStringArray &p_args);

	// The log ring (both sides use it: the editor for its own output).
	uint64_t get_log_cursor() const;
	Array get_log(uint64_t p_since, int p_max, bool p_errors_only) const;
	Vector<LogLine> get_log_lines(uint64_t p_since, int p_max, bool p_errors_only) const;

	// Shared helpers (the editor side uses them too).
	static Variant to_json(const Variant &p_value, int p_depth = 0);
	static Variant parse_value(const Variant &p_value, const Variant &p_like);
	static String describe_tree(Node *p_node, int p_depth, int p_max_lines, bool p_props, Node *p_relative_to = nullptr);
	static Array find_nodes(Node *p_root, const String &p_name, const String &p_type, const String &p_group, int p_max);
	static Dictionary get_props(Object *p_object, const Array &p_names);
	static String save_path(const String &p_path); // res://, user://, absolute, /c/... (a POSIX shell's), else res://.scratch/<p>
	static Ref<Image> image_fit(const Ref<Image> &p_image, int p_width);
	static Dictionary image_payload(const Ref<Image> &p_image, const String &p_format, int p_max_bytes);
	static String eval_source(const String &p_code, const Vector<String> &p_vars);

	AgentBridge();
	~AgentBridge();
};
