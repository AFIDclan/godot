/**************************************************************************/
/*  agent_bridge.cpp                                                      */
/**************************************************************************/

#include "agent_bridge.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/debugger/engine_debugger.h"
#include "core/input/input.h"
#include "core/input/input_event.h"
#include "core/input/input_map.h"
#include "core/io/dir_access.h"
#include "core/io/image.h"
#include "core/io/resource_loader.h"
#include "core/math/expression.h"
#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/object/script_language.h"
#include "core/os/keyboard.h"
#include "core/os/os.h"
#include "core/variant/variant_utility.h"
#include "core/version.h"
#include "main/performance.h"
#include "scene/main/canvas_item.h"
#include "scene/main/canvas_layer.h"
#include "scene/main/scene_tree.h"
#include "scene/main/viewport.h"
#include "scene/main/window.h"
#include "servers/rendering/rendering_server.h"
#ifndef _3D_DISABLED
#include "scene/3d/camera_3d.h"
#include "scene/3d/node_3d.h"
#include "scene/3d/visual_instance_3d.h"
#endif

static constexpr int LOG_RING = 4000;
static constexpr int MAX_IMAGE_BYTES = 7 * 1024 * 1024; // (a debugger message holds 8 MiB)

// ------------------------------------------------------------------------------------------------------------------
// The log ring

void AgentBridge::_add_log(const String &p_kind, const String &p_text) {
	MutexLock lock(log_mutex);
	LogLine l;
	l.seq = ++log_seq;
	l.msec = OS::get_singleton() ? OS::get_singleton()->get_ticks_msec() : 0;
	l.kind = p_kind;
	l.text = p_text;
	if (log_ring.size() < LOG_RING) {
		log_ring.push_back(l);
	} else {
		log_ring.write[log_head] = l;
		log_head = (log_head + 1) % LOG_RING;
	}
}

void AgentBridge::_print_handler(void *p_this, const String &p_string, bool p_error, bool p_rich) {
	AgentBridge *self = static_cast<AgentBridge *>(p_this);
	String s = p_string;
	if (s.ends_with("\n")) {
		s = s.substr(0, s.length() - 1);
	}
	self->_add_log(p_error ? "err" : "out", s);
}

void AgentBridge::_error_handler(void *p_this, const char *p_func, const char *p_file, int p_line, const char *p_error, const char *p_errorexp, bool p_editor_notify, ErrorHandlerType p_type) {
	AgentBridge *self = static_cast<AgentBridge *>(p_this);
	String msg = (p_errorexp && p_errorexp[0]) ? String::utf8(p_errorexp) : String::utf8(p_error);
	String file = String::utf8(p_file);
	String kind = _error_handler_type_string(p_type);
	String text = msg + "\n   at: " + String::utf8(p_func) + " (" + file + ":" + itos(p_line) + ")";
	self->_add_log(kind, text);
	if ((self->attached || self->live) && (p_type == ERR_HANDLER_SCRIPT || msg.contains("Parse Error")) && file.begins_with("res://")) {
		MutexLock lock(self->log_mutex);
		if (self->pending_script_errors.size() < 20) {
			self->pending_script_errors.push_back(kind + ": " + text);
		}
	}
}

uint64_t AgentBridge::get_log_cursor() const {
	MutexLock lock(log_mutex);
	return log_seq;
}

Vector<AgentBridge::LogLine> AgentBridge::get_log_lines(uint64_t p_since, int p_max, bool p_errors_only) const {
	MutexLock lock(log_mutex);
	Vector<LogLine> out;
	int n = log_ring.size();
	// (oldest first: from log_head when the ring is full)
	for (int i = 0; i < n; i++) {
		const LogLine &l = log_ring[(log_head + i) % n];
		if (l.seq <= p_since) {
			continue;
		}
		if (p_errors_only && (l.kind == "out")) {
			continue;
		}
		out.push_back(l);
	}
	if (p_max > 0 && out.size() > p_max) {
		out = out.slice(out.size() - p_max); // (the latest p_max)
	}
	return out;
}

Array AgentBridge::get_log(uint64_t p_since, int p_max, bool p_errors_only) const {
	Array a;
	for (const LogLine &l : get_log_lines(p_since, p_max, p_errors_only)) {
		Dictionary d;
		d["seq"] = (int64_t)l.seq;
		d["ms"] = (int64_t)l.msec;
		d["kind"] = l.kind;
		d["text"] = l.text;
		a.push_back(d);
	}
	return a;
}

// ------------------------------------------------------------------------------------------------------------------
// The registry

void AgentBridge::register_command(const String &p_name, const Callable &p_callable, const String &p_description, const Dictionary &p_params) {
	ERR_FAIL_COND_MSG(p_name.is_empty() || !p_name.is_valid_ascii_identifier(), "AgentBridge: a command's name is an identifier (letters, digits, _).");
	ERR_FAIL_COND(!p_callable.is_valid());
	if (!commands.has(p_name)) {
		command_order.push_back(p_name);
	}
	Command c;
	c.name = p_name;
	c.callable = p_callable;
	c.description = p_description;
	c.params = p_params;
	commands[p_name] = c;
	commands_dirty = true;
}

void AgentBridge::unregister_command(const String &p_name) {
	if (commands.erase(p_name)) {
		command_order.erase(p_name);
		commands_dirty = true;
	}
}

bool AgentBridge::has_command(const String &p_name) const {
	return commands.has(p_name);
}

Array AgentBridge::get_commands() const {
	Array a;
	for (const String &n : command_order) {
		const Command &c = commands[n];
		Dictionary d;
		d["name"] = c.name;
		d["description"] = c.description;
		d["params"] = to_json(c.params);
		a.push_back(d);
	}
	return a;
}

// ------------------------------------------------------------------------------------------------------------------
// Helpers

Variant AgentBridge::to_json(const Variant &p_value, int p_depth) {
	if (p_depth > 10) {
		return String("...");
	}
	switch (p_value.get_type()) {
		case Variant::NIL:
		case Variant::BOOL:
		case Variant::INT:
		case Variant::STRING:
			return p_value;
		case Variant::FLOAT: {
			double f = p_value;
			if (!Math::is_finite(f)) {
				return String(Variant(f));
			}
			return f;
		}
		case Variant::STRING_NAME:
		case Variant::NODE_PATH:
			return String(p_value);
		case Variant::DICTIONARY: {
			Dictionary in = p_value;
			Dictionary out;
			for (const KeyValue<Variant, Variant> &kv : in) {
				out[String(kv.key)] = to_json(kv.value, p_depth + 1);
			}
			return out;
		}
		case Variant::ARRAY: {
			Array in = p_value;
			Array out;
			int n = MIN(in.size(), 2000);
			for (int i = 0; i < n; i++) {
				out.push_back(to_json(in[i], p_depth + 1));
			}
			if (in.size() > n) {
				out.push_back(vformat("... %d more", in.size() - n));
			}
			return out;
		}
		case Variant::OBJECT: {
			Object *o = p_value.get_validated_object();
			if (!o) {
				return Variant();
			}
			if (Node *n = Object::cast_to<Node>(o)) {
				return vformat("%s (%s)%s", n->get_name(), n->get_class(), n->is_inside_tree() ? String(" " + String(n->get_path())) : String());
			}
			if (Resource *r = Object::cast_to<Resource>(o)) {
				return vformat("%s%s", r->get_class(), r->get_path().is_empty() ? String() : String(" " + r->get_path()));
			}
			return o->to_string();
		}
		default:
			break;
	}
	if (p_value.is_array()) { // (packed arrays)
		Array a = p_value;
		if (a.size() <= 256) {
			return to_json(a, p_depth + 1);
		}
		return vformat("%s(%d items)", Variant::get_type_name(p_value.get_type()), a.size());
	}
	return VariantUtilityFunctions::var_to_str(p_value);
}

// numbers from 'x,y,z' / '(x, y, z)' / [x, y, z] / a Vector2 / Vector3
static Array _numbers(const Variant &p_v) {
	Array out;
	switch (p_v.get_type()) {
		case Variant::STRING:
		case Variant::STRING_NAME: {
			String t = String(p_v);
			if (t.contains_char('(')) {
				t = t.get_slicec('(', 1); // (Color(0.2, 0.6, 1) / Vector3(1, 2, 3): the numbers inside)
			}
			t = t.replace(")", "").replace("[", "").replace("]", "");
			for (const String &part : t.split(",", false)) {
				out.push_back(part.strip_edges().to_float());
			}
		} break;
		case Variant::ARRAY:
		case Variant::PACKED_FLOAT32_ARRAY:
		case Variant::PACKED_FLOAT64_ARRAY:
		case Variant::PACKED_INT32_ARRAY:
		case Variant::PACKED_INT64_ARRAY: {
			Array a = p_v;
			for (const Variant &e : a) {
				out.push_back(double(e));
			}
		} break;
		case Variant::VECTOR2: {
			Vector2 v = p_v;
			out.push_back(v.x);
			out.push_back(v.y);
		} break;
		case Variant::VECTOR3: {
			Vector3 v = p_v;
			out.push_back(v.x);
			out.push_back(v.y);
			out.push_back(v.z);
		} break;
		default:
			break;
	}
	return out;
}

static bool _is_vectorish(Variant::Type t) {
	switch (t) {
		case Variant::VECTOR2:
		case Variant::VECTOR2I:
		case Variant::VECTOR3:
		case Variant::VECTOR3I:
		case Variant::VECTOR4:
		case Variant::VECTOR4I:
		case Variant::COLOR:
		case Variant::QUATERNION:
		case Variant::NIL:
		case Variant::ARRAY:
			return true;
		default:
			return false;
	}
}

Variant AgentBridge::parse_value(const Variant &p_value, const Variant &p_like) {
	Variant v = p_value;
	const Variant::Type lt = p_like.get_type();
	if (v.get_type() == Variant::STRING && lt != Variant::STRING && lt != Variant::STRING_NAME && lt != Variant::NODE_PATH) {
		String t = String(v).strip_edges();
		if (t.contains_char(',') && !t.contains_char('(') && !t.begins_with("[") && !t.begins_with("{") && _is_vectorish(lt)) {
			Array a;
			for (const String &part : t.split(",")) {
				a.push_back(part.strip_edges().to_float());
			}
			v = a;
		} else if (t.is_valid_float() || t == "true" || t == "false" || t == "null" || t.contains_char('(') || t.begins_with("[") || t.begins_with("{") || t.begins_with("\"") || t.begins_with("&")) {
			v = VariantUtilityFunctions::str_to_var(t);
			if (v.get_type() == Variant::NIL && t != "null" && lt != Variant::NIL && lt != Variant::ARRAY && _is_vectorish(lt)) {
				v = _numbers(t); // what str_to_var refuses, e.g. Color(0.2, 0.6, 1) with three numbers
			}
		}
	}
	if (lt == Variant::NIL || v.get_type() == lt) {
		return v;
	}
	if (v.get_type() == Variant::ARRAY) {
		Array a = v;
		auto f = [&](int i) -> double { return i < a.size() ? double(a[i]) : 0.0; };
		switch (lt) {
			case Variant::VECTOR2:
				return Vector2(f(0), f(1));
			case Variant::VECTOR2I:
				return Vector2i(f(0), f(1));
			case Variant::VECTOR3:
				return Vector3(f(0), f(1), f(2));
			case Variant::VECTOR3I:
				return Vector3i(f(0), f(1), f(2));
			case Variant::VECTOR4:
				return Vector4(f(0), f(1), f(2), f(3));
			case Variant::VECTOR4I:
				return Vector4i(f(0), f(1), f(2), f(3));
			case Variant::COLOR:
				return Color(f(0), f(1), f(2), a.size() > 3 ? f(3) : 1.0);
			case Variant::QUATERNION:
				return Quaternion(f(0), f(1), f(2), a.size() > 3 ? f(3) : 1.0);
			default:
				break;
		}
	}
	if (lt == Variant::OBJECT && v.get_type() == Variant::STRING) { // (a resource by path)
		String path = v;
		if (path.begins_with("res://") || path.begins_with("user://")) {
			Ref<Resource> res = ResourceLoader::load(path);
			if (res.is_valid()) {
				return res;
			}
		}
		return v;
	}
	if (Variant::can_convert(v.get_type(), lt)) {
		return VariantUtilityFunctions::type_convert(v, lt);
	}
	return v;
}

String AgentBridge::describe_tree(Node *p_node, int p_depth, int p_max_lines, bool p_props, Node *p_relative_to) {
	String out;
	int lines = 0;
	struct Item {
		Node *node;
		int level;
	};
	List<Item> stack;
	stack.push_back({ p_node, 0 });
	while (!stack.is_empty()) {
		Item it = stack.back()->get();
		stack.pop_back();
		Node *n = it.node;
		if (lines >= p_max_lines) {
			out += "... (truncated: raise max_lines or look deeper from a child)\n";
			break;
		}
		String line = String("  ").repeat(it.level) + String(n->get_name()) + " (" + n->get_class() + ")";
		Ref<Script> s = n->get_script();
		if (s.is_valid()) {
			line += " [" + (s->get_path().is_empty() ? String("built-in script") : s->get_path().get_file()) + "]";
		}
		if (!n->get_scene_file_path().is_empty() && n != p_node) {
			line += " <" + n->get_scene_file_path().get_file() + ">";
		}
#ifndef _3D_DISABLED
		if (p_props) {
			if (Node3D *n3 = Object::cast_to<Node3D>(n)) {
				if (n3->is_inside_tree()) {
					Vector3 g = n3->get_global_position();
					line += vformat(" @ %.2f, %.2f, %.2f", g.x, g.y, g.z);
				}
				if (!n3->is_visible()) {
					line += " hidden";
				}
			}
		}
#endif
		if (CanvasItem *ci = Object::cast_to<CanvasItem>(n)) {
			if (p_props && !ci->is_visible()) {
				line += " hidden";
			}
		}
		int cc = n->get_child_count(false);
		if (it.level >= p_depth && cc > 0) {
			line += vformat("  ... %d children", cc);
		}
		out += line + "\n";
		lines++;
		if (it.level < p_depth) {
			for (int i = cc - 1; i >= 0; i--) {
				stack.push_back({ n->get_child(i, false), it.level + 1 });
			}
		}
	}
	return out;
}

Array AgentBridge::find_nodes(Node *p_root, const String &p_name, const String &p_type, const String &p_group, int p_max) {
	Array out;
	String pat = p_name.is_empty() ? String("*") : p_name;
	List<Node *> q;
	q.push_back(p_root);
	while (!q.is_empty() && out.size() < p_max) {
		Node *n = q.front()->get();
		q.pop_front();
		bool ok = String(n->get_name()).matchn(pat);
		if (ok && !p_type.is_empty()) {
			ok = n->is_class(p_type);
			if (!ok) {
				Ref<Script> s = n->get_script();
				ok = s.is_valid() && (s->get_global_name() == StringName(p_type) || s->get_path().get_file().get_basename() == p_type);
			}
		}
		if (ok && !p_group.is_empty()) {
			ok = n->is_in_group(p_group);
		}
		if (ok && n != p_root) {
			out.push_back(String(p_root->get_path_to(n)) + " (" + n->get_class() + ")");
		}
		for (int i = 0; i < n->get_child_count(false); i++) {
			q.push_back(n->get_child(i, false));
		}
	}
	return out;
}

Dictionary AgentBridge::get_props(Object *p_object, const Array &p_names) {
	Dictionary d;
	if (p_names.is_empty()) {
		List<PropertyInfo> plist;
		p_object->get_property_list(&plist);
		int n = 0;
		for (const PropertyInfo &pi : plist) {
			if (!(pi.usage & PROPERTY_USAGE_EDITOR) || (pi.usage & (PROPERTY_USAGE_GROUP | PROPERTY_USAGE_CATEGORY | PROPERTY_USAGE_SUBGROUP))) {
				continue;
			}
			if (n++ >= 150) {
				d["..."] = "more: name them";
				break;
			}
			d[pi.name] = to_json(p_object->get(pi.name));
		}
		return d;
	}
	for (const Variant &v : p_names) {
		String name = v;
		bool valid = false;
		Variant val = p_object->get_indexed(NodePath(name).get_as_property_path().get_subnames(), &valid);
		d[name] = valid ? to_json(val) : Variant("<no such property>");
	}
	return d;
}




String AgentBridge::save_path(const String &p_path) {
	String p = p_path.strip_edges().replace_char('\\', '/');
	if (p.begins_with("res://") || p.begins_with("user://")) {
		return ProjectSettings::get_singleton()->globalize_path(p);
	}
	// a POSIX shell's drive path (/c/git/...: Git Bash, MSYS) as Windows writes it
	if (p.length() > 3 && p[0] == '/' && is_ascii_alphabet_char(p[1]) && p[2] == '/') {
		return p.substr(1, 1).to_upper() + ":" + p.substr(2);
	}
	if (p.is_absolute_path()) {
		return p;
	}
	return ProjectSettings::get_singleton()->globalize_path("res://.scratch/" + p);
}

Ref<Image> AgentBridge::image_fit(const Ref<Image> &p_image, int p_width) {
	if (p_image.is_null() || p_image->is_empty()) {
		return p_image;
	}
	Ref<Image> img = p_image->duplicate();
	if (img->is_compressed()) {
		img->decompress();
	}
	if (img->get_format() != Image::FORMAT_RGB8) {
		img->convert(Image::FORMAT_RGB8);
	}
	if (p_width > 0 && img->get_width() > p_width) {
		int h = MAX(1, int(Math::round(double(img->get_height()) * p_width / img->get_width())));
		img->resize(p_width, h, Image::INTERPOLATE_LANCZOS);
	}
	return img;
}

Dictionary AgentBridge::image_payload(const Ref<Image> &p_image, const String &p_format, int p_max_bytes) {
	Dictionary d;
	Vector<uint8_t> bytes;
	String mime = "image/png";
	if (p_format == "jpg" || p_format == "jpeg") {
		bytes = p_image->save_jpg_to_buffer(0.9);
		mime = "image/jpeg";
	} else {
		bytes = p_image->save_png_to_buffer();
	}
	if (bytes.size() > p_max_bytes) {
		bytes = p_image->save_jpg_to_buffer(0.85);
		mime = "image/jpeg";
	}
	d["bytes"] = bytes;
	d["mime"] = mime;
	d["w"] = p_image->get_width();
	d["h"] = p_image->get_height();
	return d;
}

String AgentBridge::eval_source(const String &p_code, const Vector<String> &p_vars) {
	String src = "@tool\nextends RefCounted\n";
	for (const String &v : p_vars) {
		src += "var " + v + "\n";
	}
	src += "func run():\n";
	Vector<String> lines = p_code.replace("\r\n", "\n").split("\n");
	bool any = false;
	for (const String &l : lines) {
		if (!l.strip_edges().is_empty()) {
			any = true;
		}
		src += "\t" + l + "\n";
	}
	if (!any) {
		src += "\tpass\n";
	}
	return src;
}

// ------------------------------------------------------------------------------------------------------------------
// The game side

void AgentBridge::initialize() {
	GLOBAL_DEF(PropertyInfo(Variant::STRING, "agent_bridge/commands_script", PROPERTY_HINT_FILE, "*.gd"), "res://dev/agent_commands.gd");
	GLOBAL_DEF("agent_bridge/main_switches", "");
	// the game's scripts run in the editor too, so its world can be built live inside it (README, "The live world")
	GLOBAL_DEF_RST("agent_bridge/live_world", false);
	if (Engine::get_singleton()->is_editor_hint() || !EngineDebugger::is_active()) {
		return;
	}
	// a game the agent editor started (its Play or the play tool): the editor sets AGENT_BRIDGE_EDITOR for its children
	// (the command line can't tell: Main keeps --remote-debug out of OS::get_cmdline_args)
	if (OS::get_singleton()->get_environment("AGENT_BRIDGE_EDITOR").is_empty()) {
		return;
	}
	attached = true;
	EngineDebugger::register_message_capture("agent", EngineDebugger::Capture(this, &AgentBridge::_capture));
	callable_mp(this, &AgentBridge::_game_start).call_deferred();
}

void AgentBridge::_game_start() {
	if (started) {
		return;
	}
	started = true;
	_hook();
	SceneTree *st = SceneTree::get_singleton();
	if (st) {
		_add_commands(st->get_root());
	}
	_send_hello();
}

Node *AgentBridge::_add_commands(Node *p_parent) {
	String path = GLOBAL_GET("agent_bridge/commands_script");
	if (path.is_empty() || !ResourceLoader::exists(path)) {
		return nullptr;
	}
	Ref<Script> s = ResourceLoader::load(path);
	if (s.is_null() || !s->can_instantiate()) {
		ERR_PRINT("AgentBridge: " + path + " doesn't load (a parse error?).");
		return nullptr;
	}
	Object *o = ClassDB::instantiate(s->get_instance_base_type());
	Node *n = Object::cast_to<Node>(o);
	if (!n) {
		if (o) {
			memdelete(o);
		}
		ERR_PRINT("AgentBridge: " + path + " must extend Node.");
		return nullptr;
	}
	n->set_script(s);
	n->set_name("AgentCommands");
	p_parent->add_child(n);
	return n;
}

// ------------------------------------------------------------------------------------------------------------------
// The live world (the editor)

Viewport *AgentBridge::_root() const {
	if (live) {
		if (Viewport *v = ObjectDB::get_instance<Viewport>(live_viewport)) {
			return v;
		}
	}
	return SceneTree::get_singleton()->get_root();
}

Node *AgentBridge::_scene() const {
	if (live) {
		if (Node *n = ObjectDB::get_instance<Node>(live_scene)) {
			return n;
		}
	}
	return Engine::get_singleton()->is_editor_hint() ? nullptr : SceneTree::get_singleton()->get_current_scene();
}

Node *AgentBridge::get_live_scene() const {
	return live ? ObjectDB::get_instance<Node>(live_scene) : nullptr;
}

void AgentBridge::_send(const String &p_message, const Array &p_data) {
	if (live) {
		if (live_sink.is_valid()) {
			live_sink.call(p_message, p_data);
		}
		return;
	}
	if (EngineDebugger::is_active()) {
		EngineDebugger::get_singleton()->send_message(p_message, p_data);
	}
}

void AgentBridge::live_attach(Node *p_viewport, Node *p_scene) {
	Viewport *v = Object::cast_to<Viewport>(p_viewport);
	ERR_FAIL_COND_MSG(!Engine::get_singleton()->is_editor_hint(), "live_attach: in the editor only.");
	ERR_FAIL_COND(!v || !p_scene);
	live_viewport = v->get_instance_id();
	live_scene = p_scene->get_instance_id();
	live = true;
	_hook();
	if (!ObjectDB::get_instance(live_commands)) {
		if (Node *n = _add_commands(v)) {
			live_commands = n->get_instance_id();
		}
	}
	_send_hello();
}

bool AgentBridge::_live_turn(const String &p_op, const Dictionary &p_args) const {
	return !live || !live_gate.is_valid() || bool(live_gate.call(p_args.get("_agent", String()), p_op, p_args));
}

void AgentBridge::live_request(int p_req, const String &p_op, const Dictionary &p_args) {
	if (!_live_turn(p_op, p_args)) {
		live_queue.push_back({ p_req, p_op, p_args });
		return;
	}
	_handle(p_req, p_op, p_args);
}

bool AgentBridge::watch_files() {
	return file_watch.is_running() || file_watch.start(ProjectSettings::get_singleton()->globalize_path("res://"));
}

// Every live object of a class (or of one extending it): what no list of nodes or resources names, such as a shader
// made at run time. Debug builds.
Array AgentBridge::live_objects(const String &p_class) {
	struct Find {
		StringName cls;
		Array found;
	} find;
	find.cls = p_class;
#ifdef DEBUG_ENABLED
	ObjectDB::debug_objects([](Object *p_object, void *p_find) {
		Find *f = (Find *)p_find;
		if (!p_object->is_class(f->cls)) {
			return;
		}
		RefCounted *rc = Object::cast_to<RefCounted>(p_object);
		if (rc) {
			Ref<RefCounted> ref(rc); // (Empty when it's on its way out.)
			if (ref.is_valid()) {
				f->found.push_back(ref);
			}
		} else {
			f->found.push_back(p_object);
		}
	},
			&find);
#endif
	return find.found;
}

PackedStringArray AgentBridge::take_changed_files() {
	PackedStringArray out;
	for (const String &c : file_watch.take()) {
		if (c == "*") {
			out.push_back(c);
		} else if (!c.begins_with(".")) { // (.godot, .scratch)
			out.push_back("res://" + c);
		}
	}
	return out;
}

void AgentBridge::live_detach() {
	if (!live) {
		return;
	}
	for (const Waiting &w : live_queue) {
		_reply_error(w.req, "the live world was stopped", get_log_cursor());
	}
	live_queue.clear();
	for (const Task &t : tasks) {
		_reply_error(t.req, "the live world was stopped", get_log_cursor());
	}
	tasks.clear();
	_send("agent:bye", Array());
	if (Node *n = ObjectDB::get_instance<Node>(live_commands)) {
		n->queue_free();
	}
	live_commands = ObjectID();
	commands.clear();
	command_order.clear();
	camera_hold = false;
	live = false;
}

// (OS keeps set_cmdline for Main; the live world starts the game's scripts with switches of their own)
struct UserArgs : public OS {
	using OS::set_cmdline;
};

void AgentBridge::set_user_args(const PackedStringArray &p_args) {
	List<String> args;
	for (const String &a : p_args) {
		args.push_back(a);
	}
	(OS::get_singleton()->*(&UserArgs::set_cmdline))(OS::get_singleton()->get_executable_path().utf8().get_data(), OS::get_singleton()->get_cmdline_args(), args);
}

void AgentBridge::_hook() {
	if (hooked) {
		return;
	}
	SceneTree *st = SceneTree::get_singleton();
	if (!st) {
		return;
	}
	hooked = true;
	st->connect("process_frame", callable_mp(this, &AgentBridge::_on_process_frame));
	RenderingServer::get_singleton()->connect("frame_pre_draw", callable_mp(this, &AgentBridge::_on_pre_draw));
}

void AgentBridge::_on_pre_draw() {
	// the override camera held against the game's own (a cutscene's, the player's) until released: asserted after
	// every script has run, just before the frame is drawn
#ifndef _3D_DISABLED
	if (camera_hold) {
		Camera3D *cam = ObjectDB::get_instance<Camera3D>(camera_id);
		if (cam && cam->is_inside_tree() && !cam->is_current()) {
			Camera3D *other = cam->get_viewport()->get_camera_3d();
			if (other && other != cam) {
				camera_prev_id = other->get_instance_id(); // (released back to the camera the game wants now)
			}
			cam->make_current();
		}
	}
#endif
}

Dictionary AgentBridge::_hello_info() const {
	Dictionary d;
	d["pid"] = OS::get_singleton()->get_process_id();
	SceneTree *st = SceneTree::get_singleton();
	Node *cs = st ? _scene() : nullptr;
	d["scene"] = cs ? cs->get_scene_file_path() : String();
	d["commands"] = get_commands();
	PackedStringArray sw;
	for (const String &a : OS::get_singleton()->get_cmdline_user_args()) {
		sw.push_back(a);
	}
	d["switches"] = sw;
	d["engine"] = GODOT_VERSION_FULL_BUILD;
	if (st) {
		d["window"] = to_json(_root()->get_visible_rect().size);
	}
	return d;
}

void AgentBridge::_send_hello() {
	Array a;
	a.push_back(_hello_info());
	_send("agent:hello", a);
	commands_dirty = false;
}

Error AgentBridge::_capture(void *p_user, const String &p_msg, const Array &p_args, bool &r_captured) {
	AgentBridge *self = static_cast<AgentBridge *>(p_user);
	r_captured = true;
	if (p_msg == "req") {
		ERR_FAIL_COND_V(p_args.size() < 3, ERR_INVALID_DATA);
		const Waiting w = { p_args[0], p_args[1], p_args[2] };
		// With a debugger attached GDScript polls it every few thousand lines (line_poll), so a message can arrive in the
		// middle of any script's function: run there, an eval or a command would change the world under that function.
		// So a call waits for the next process_frame (sent while the tree is paused too), in the order the calls came.
		// At a debugger break or in a long load there are no frames: it waits, and is answered after.
		self->_hook();
		if (!self->hooked || w.op == "hello") {
			self->_handle(w.req, w.op, w.args); // (no tree yet: says so; hello only reads)
		} else {
			self->game_queue.push_back(w);
		}
		return OK;
	}
	r_captured = false;
	return ERR_SKIP;
}

void AgentBridge::_reply(int p_req, const Dictionary &p_result, uint64_t p_log_from) {
	Dictionary r = p_result;
	if (!r.has("ok")) {
		r["ok"] = true;
	}
	Array errs;
	for (const LogLine &l : get_log_lines(p_log_from, 12, true)) {
		errs.push_back(l.kind + ": " + l.text);
	}
	if (!errs.is_empty()) {
		r["log_errors"] = errs;
	}
	Array a;
	a.push_back(p_req);
	a.push_back(r);
	_send("agent:reply", a);
}

void AgentBridge::_reply_error(int p_req, const String &p_error, uint64_t p_log_from) {
	Dictionary r;
	r["ok"] = false;
	r["error"] = p_error;
	_reply(p_req, r, p_log_from);
}

void AgentBridge::_add_image(Dictionary &r_result, const Ref<Image> &p_image, const Dictionary &p_args) const {
	if (p_image.is_null() || p_image->is_empty()) {
		return;
	}
	Ref<Image> full = p_image;
	String save = p_args.get("save", String());
	if (!save.is_empty()) {
		Ref<Image> s = image_fit(full, 0);
		String path = save_path(save);
		DirAccess::make_dir_recursive_absolute(path.get_base_dir());
		Error err = path.ends_with(".jpg") ? s->save_jpg(path, 0.92) : s->save_png(path);
		if (err == OK) {
			r_result["saved"] = path;
		} else {
			r_result["save_error"] = vformat("%s: %s", path, error_names[err]);
		}
	}
	Ref<Image> img = image_fit(full, int(p_args.get("width", 1280)));
	Array images = r_result.get("images", Array());
	images.push_back(image_payload(img, p_args.get("format", "jpg"), MAX_IMAGE_BYTES));
	r_result["images"] = images;
}

Dictionary AgentBridge::_shot(const Dictionary &p_args) const {
	Dictionary r;
	SceneTree *st = SceneTree::get_singleton();
	Ref<Image> img = _root()->get_texture()->get_image();
	if (img.is_null()) {
		r["ok"] = false;
		r["error"] = "no picture (the window minimised?)";
		return r;
	}
	r["size"] = to_json(img->get_size());
	_add_image(r, img, p_args);
	return r;
}

bool AgentBridge::_shot_setup(Task &r_task, String &r_error) {
#ifndef _3D_DISABLED
	SceneTree *st = SceneTree::get_singleton();
	Viewport *vp = _root();
	Camera3D *cur = vp->get_camera_3d();
	if (r_task.args.has("camera")) {
		// (through a given camera: it made current for the picture, the one before put back)
		Camera3D *c = Object::cast_to<Camera3D>(_node(r_task.args["camera"], r_error));
		if (!c) {
			r_error = r_error.is_empty() ? String("that node isn't a Camera3D") : r_error;
			return false;
		}
		r_task.restore_cam = cur ? cur->get_instance_id() : ObjectID();
		c->make_current();
		bool held = camera_hold;
		camera_hold = false; // (the override camera lets go for the picture)
		r_task.result["held"] = held;
		return true;
	}
	// one object alone: every other mesh hidden, the screen layers too, a camera framing its bounds
	Node *target = _node(r_task.args["isolate"], r_error);
	if (!target) {
		return false;
	}
	AABB box;
	bool any = false;
	TypedArray<Node> geo = target->find_children("*", "GeometryInstance3D", true, false);
	geo.push_back(target);
	for (const Variant &v : geo) {
		GeometryInstance3D *g = Object::cast_to<GeometryInstance3D>(v.get_validated_object());
		if (g && g->is_visible_in_tree()) {
			AABB b = g->get_global_transform().xform(g->get_aabb());
			box = any ? box.merge(b) : b;
			any = true;
		}
	}
	if (!any) {
		r_error = "nothing visible to draw under " + String(r_task.args["isolate"]);
		return false;
	}
	TypedArray<Node> all = _root()->find_children("*", "GeometryInstance3D", true, false);
	for (const Variant &v : all) {
		GeometryInstance3D *g = Object::cast_to<GeometryInstance3D>(v.get_validated_object());
		if (g && g->is_visible() && g != target && !target->is_ancestor_of(g)) {
			g->set_visible(false);
			r_task.hidden.push_back(g->get_instance_id());
		}
	}
	TypedArray<Node> layers = _root()->find_children("*", "CanvasLayer", true, false);
	for (const Variant &v : layers) {
		CanvasLayer *l = Object::cast_to<CanvasLayer>(v.get_validated_object());
		if (l && l->is_visible()) {
			l->set_visible(false);
			r_task.hidden.push_back(l->get_instance_id());
		}
	}
	// what is drawn without nodes (the fork's GPU scene, RenderingServer instances) can't be hidden: the camera sees
	// one render layer only, given to the target's meshes and to every light for the picture
	const uint32_t iso = 1u << 19;
	auto relayer = [&](VisualInstance3D *p_vi) {
		r_task.relayered.push_back(Pair<ObjectID, uint32_t>(p_vi->get_instance_id(), p_vi->get_layer_mask()));
		p_vi->set_layer_mask(p_vi->get_layer_mask() | iso);
	};
	for (const Variant &v : geo) {
		if (GeometryInstance3D *g = Object::cast_to<GeometryInstance3D>(v.get_validated_object())) {
			relayer(g);
		}
	}
	TypedArray<Node> lights = _root()->find_children("*", "Light3D", true, false);
	for (const Variant &v : lights) {
		if (VisualInstance3D *l = Object::cast_to<VisualInstance3D>(v.get_validated_object())) {
			relayer(l);
		}
	}
	Camera3D *cam = memnew(Camera3D);
	cam->set_name("AgentIsolateCamera");
	cam->set_cull_mask(iso);
	if (cur) {
		cam->set_environment(cur->get_environment());
		cam->set_attributes(cur->get_attributes());
		cam->set_compositor(cur->get_compositor());
	}
	double fov = r_task.args.get("fov", 40.0);
	cam->set_fov(fov);
	_root()->add_child(cam);
	double yaw = Math::deg_to_rad(double(r_task.args.get("yaw", 35.0)));
	double pitch = Math::deg_to_rad(double(r_task.args.get("pitch", -20.0)));
	Basis b = Basis::from_euler(Vector3(pitch, yaw, 0.0));
	Vector3 centre = box.get_center();
	double radius = MAX(0.05, box.size.length() * 0.5);
	double dist = radius / Math::sin(Math::deg_to_rad(fov * 0.5)) * 1.1;
	Transform3D t(b, centre + b.get_column(2) * dist);
	cam->set_global_transform(t);
	cam->set_near(MAX(0.01, dist - radius * 2.0) * 0.5);
	cam->set_far(dist + radius * 4.0 + 10.0);
	r_task.restore_cam = cur ? cur->get_instance_id() : ObjectID();
	r_task.temp_cam = cam->get_instance_id();
	cam->make_current();
	camera_hold = false;
	Dictionary d;
	d["bounds_centre"] = to_json(centre);
	d["bounds_size"] = to_json(box.size);
	d["hidden"] = r_task.hidden.size();
	r_task.result["isolate"] = d;
	return true;
#else
	r_error = "no 3D in this build";
	return false;
#endif
}

void AgentBridge::_shot_restore(Task &p_task) {
#ifndef _3D_DISABLED
	for (const ObjectID &id : p_task.hidden) {
		Object *o = ObjectDB::get_instance(id);
		if (Node3D *n = Object::cast_to<Node3D>(o)) {
			n->set_visible(true);
		} else if (CanvasLayer *l = Object::cast_to<CanvasLayer>(o)) {
			l->set_visible(true);
		}
	}
	p_task.hidden.clear();
	for (const Pair<ObjectID, uint32_t> &p : p_task.relayered) {
		if (VisualInstance3D *vi = ObjectDB::get_instance<VisualInstance3D>(p.first)) {
			vi->set_layer_mask(p.second);
		}
	}
	p_task.relayered.clear();
	if (Camera3D *tc = ObjectDB::get_instance<Camera3D>(p_task.temp_cam)) {
		tc->queue_free();
	}
	if (Camera3D *rc = ObjectDB::get_instance<Camera3D>(p_task.restore_cam)) {
		if (rc->is_inside_tree()) {
			rc->make_current();
		}
	}
	if (p_task.result.has("held") && bool(p_task.result["held"])) {
		camera_hold = true;
	}
	if (ObjectDB::get_instance(camera_id) && !p_task.temp_cam.is_null()) {
		camera_hold = true; // (an override camera there before: it takes over again)
	}
#endif
}

Node *AgentBridge::_node(const String &p_path, String &r_error) const {
	SceneTree *st = SceneTree::get_singleton();
	Node *base = _scene();
	if (!base) {
		base = _root();
	}
	if (p_path.is_empty() || p_path == ".") {
		return base;
	}
	Node *n = nullptr;
	if (p_path.begins_with("/")) {
		n = _root()->get_node_or_null(NodePath(p_path));
	} else {
		n = base->get_node_or_null(NodePath(p_path));
		if (!n) {
			n = st->get_root()->get_node_or_null(NodePath(p_path)); // (an autoload by name)
		}
	}
	if (!n) {
		r_error = "no node " + p_path + " (paths are from the current scene, or /root/...)";
	}
	return n;
}

static Dictionary _value_result(const Variant &p_value, const Dictionary &p_args) {
	// (Images anywhere at the top of a returned Dictionary, or in its "images" list, come back as pictures)
	Dictionary r;
	Array images;
	Variant data = p_value;
	auto take = [&](const Variant &v) -> bool {
		Ref<Image> img = v;
		if (img.is_valid()) {
			Ref<Image> fit = AgentBridge::image_fit(img, int(p_args.get("width", 1280)));
			images.push_back(AgentBridge::image_payload(fit, p_args.get("format", "jpg"), MAX_IMAGE_BYTES));
			return true;
		}
		return false;
	};
	if (p_value.get_type() == Variant::OBJECT && take(p_value)) {
		data = Variant();
	} else if (p_value.get_type() == Variant::DICTIONARY) {
		Dictionary in = p_value;
		Dictionary out;
		for (const KeyValue<Variant, Variant> &kv : in) {
			if (take(kv.value)) {
				continue;
			}
			if (kv.value.get_type() == Variant::ARRAY) {
				Array a = kv.value;
				Array rest;
				for (const Variant &e : a) {
					if (!take(e)) {
						rest.push_back(e);
					}
				}
				if (rest.is_empty() && !a.is_empty()) {
					continue;
				}
				out[kv.key] = rest;
				continue;
			}
			out[kv.key] = kv.value;
		}
		data = out;
	}
	r["data"] = AgentBridge::to_json(data);
	if (!images.is_empty()) {
		r["images"] = images;
	}
	return r;
}

void AgentBridge::_async_done(const Variant &p_value, int p_req, uint64_t p_log_from) {
	Dictionary args;
	_reply(p_req, _value_result(p_value, args), p_log_from);
	// (the state and the instance let go a moment later: it is emitting this now and may hold its last reference here)
	callable_mp(this, &AgentBridge::_release_async).call_deferred(p_req);
}

void AgentBridge::_release_async(int p_req) {
	pending_async.erase(p_req);
}

Variant AgentBridge::_run_code(const String &p_code, int p_req, uint64_t p_log_from, bool &r_async, String &r_error) {
	r_async = false;
	SceneTree *st = SceneTree::get_singleton();
	Vector<String> vars = { "root", "scene", "tree", "camera" };
	Object *so = ClassDB::instantiate("GDScript");
	Ref<Script> script = Object::cast_to<Script>(so);
	if (script.is_null()) {
		if (so) {
			memdelete(so);
		}
		r_error = "no GDScript in this build";
		return Variant();
	}
	script->set_source_code(eval_source(p_code, vars));
	Error err = script->reload();
	if (err != OK) {
		r_error = "the code doesn't parse";
		Array errs = get_log(p_log_from, 6, true);
		for (const Variant &e : errs) {
			r_error += "\n" + String(Dictionary(e).get("text", ""));
		}
		return Variant();
	}
	Ref<RefCounted> inst;
	inst.instantiate();
	inst->set_script(script);
	inst->set("root", _root());
	inst->set("scene", _scene());
	inst->set("tree", st);
	inst->set("camera", _root()->get_camera_3d());
	Callable::CallError ce;
	Variant ret = inst->callp("run", nullptr, 0, ce);
	if (ce.error != Callable::CallError::CALL_OK) {
		r_error = "the code failed to run";
		return Variant();
	}
	Object *o = ret.get_validated_object();
	if (o && o->get_class_name() == StringName("GDScriptFunctionState")) {
		r_async = true;
		pending_async[p_req] = Vector<Variant>{ ret, Variant(inst) };
		o->connect("completed", callable_mp(this, &AgentBridge::_async_done).bind(p_req, p_log_from), Object::CONNECT_ONE_SHOT);
		return Variant();
	}
	return ret;
}

Dictionary AgentBridge::_camera(const Dictionary &p_args, String &r_error) {
	Dictionary r;
#ifndef _3D_DISABLED
	SceneTree *st = SceneTree::get_singleton();
	Viewport *root = _root();
	if (bool(p_args.get("release", false))) {
		_camera_release();
		Camera3D *c = root->get_camera_3d();
		r["released"] = true;
		r["camera"] = c ? String(c->get_path()) : String();
		return r;
	}
	Camera3D *cur = root->get_camera_3d();
	Camera3D *cam = ObjectDB::get_instance<Camera3D>(camera_id);
	if (!cam) {
		cam = memnew(Camera3D);
		cam->set_name("AgentCamera");
		if (cur) {
			cam->set_fov(cur->get_fov());
			cam->set_near(cur->get_near());
			cam->set_far(cur->get_far());
			cam->set_environment(cur->get_environment());
			cam->set_attributes(cur->get_attributes());
			cam->set_compositor(cur->get_compositor());
			cam->set_cull_mask(cur->get_cull_mask());
		} else {
			cam->set_far(20000);
		}
		root->add_child(cam);
		if (cur) {
			cam->set_global_transform(cur->get_global_transform());
		}
		camera_id = cam->get_instance_id();
		camera_prev_id = cur ? cur->get_instance_id() : ObjectID();
	}
	Transform3D t = cam->get_global_transform();
	Vector3 euler = t.basis.get_euler();
	double pitch = Math::rad_to_deg(euler.x);
	double yaw = Math::rad_to_deg(euler.y);
	Vector3 pos = t.origin;
	Array c = _numbers(p_args.get("cam", Variant()));
	if (c.size() >= 3) {
		pos = Vector3(c[0], c[1], c[2]);
	}
	if (c.size() >= 4) {
		yaw = c[3];
	}
	if (c.size() >= 5) {
		pitch = c[4];
	}
	if (p_args.has("pos")) {
		Array a = _numbers(p_args["pos"]);
		if (a.size() >= 3) {
			pos = Vector3(a[0], a[1], a[2]);
		}
	}
	if (p_args.has("yaw")) {
		yaw = p_args["yaw"];
	}
	if (p_args.has("pitch")) {
		pitch = p_args["pitch"];
	}
	Transform3D nt;
	nt.origin = pos;
	nt.basis = Basis::from_euler(Vector3(Math::deg_to_rad(pitch), Math::deg_to_rad(yaw), 0.0));
	cam->set_global_transform(nt);
	if (p_args.has("look_at")) {
		Array a = _numbers(p_args["look_at"]);
		if (a.size() >= 3) {
			Vector3 target(a[0], a[1], a[2]);
			if (!target.is_equal_approx(pos)) {
				cam->look_at_from_position(pos, target, Vector3(0, 1, 0));
			}
		}
	}
	if (p_args.has("fov")) {
		cam->set_fov(p_args["fov"]);
	}
	if (p_args.has("far")) {
		cam->set_far(p_args["far"]);
	}
	cam->make_current();
	camera_hold = bool(p_args.get("hold", true));
	if (p_args.has("hide_ui")) {
		_set_ui_hidden(bool(p_args["hide_ui"]));
	}
	Transform3D g = cam->get_global_transform();
	Vector3 e = g.basis.get_euler();
	Array out;
	out.push_back(Math::snapped(g.origin.x, 0.01));
	out.push_back(Math::snapped(g.origin.y, 0.01));
	out.push_back(Math::snapped(g.origin.z, 0.01));
	out.push_back(Math::snapped(Math::rad_to_deg(e.y), 0.1));
	out.push_back(Math::snapped(Math::rad_to_deg(e.x), 0.1));
	r["cam"] = out;
	r["fov"] = cam->get_fov();
	r["hold"] = camera_hold;
	Camera3D *prev = ObjectDB::get_instance<Camera3D>(camera_prev_id);
	r["game_camera"] = prev ? String(prev->get_path()) : String();
#else
	r_error = "no 3D in this build";
#endif
	return r;
}

void AgentBridge::_camera_release() {
#ifndef _3D_DISABLED
	Camera3D *cam = ObjectDB::get_instance<Camera3D>(camera_id);
	Camera3D *prev = ObjectDB::get_instance<Camera3D>(camera_prev_id);
	camera_hold = false;
	if (cam) {
		if (prev && prev->is_inside_tree()) {
			prev->make_current();
		}
		cam->queue_free();
	}
	camera_id = ObjectID();
	camera_prev_id = ObjectID();
	_set_ui_hidden(false);
#endif
}

void AgentBridge::_set_ui_hidden(bool p_hidden) {
	if (!p_hidden) {
		for (const ObjectID &id : hidden_layers) {
			if (CanvasLayer *l = ObjectDB::get_instance<CanvasLayer>(id)) {
				l->set_visible(true);
			}
		}
		hidden_layers.clear();
		return;
	}
	SceneTree *st = SceneTree::get_singleton();
	TypedArray<Node> layers = _root()->find_children("*", "CanvasLayer", true, false);
	for (const Variant &v : layers) {
		CanvasLayer *l = Object::cast_to<CanvasLayer>(v.get_validated_object());
		if (l && l->is_visible()) {
			l->set_visible(false);
			hidden_layers.push_back(l->get_instance_id());
		}
	}
}

Ref<InputEvent> AgentBridge::_make_event(const Dictionary &p_args, bool p_pressed, String &r_error) const {
	if (p_args.has("action")) {
		String act = p_args["action"];
		if (!InputMap::get_singleton()->has_action(act)) {
			r_error = "no input action " + act;
			return Ref<InputEvent>();
		}
		Ref<InputEventAction> ev;
		ev.instantiate();
		ev->set_action(act);
		ev->set_pressed(p_pressed);
		ev->set_strength(p_pressed ? float(p_args.get("strength", 1.0)) : 0.0f);
		return ev;
	}
	if (p_args.has("key")) {
		String spec = p_args["key"];
		Vector<String> parts = spec.split("+");
		Ref<InputEventKey> ev;
		ev.instantiate();
		Key k = Key::NONE;
		for (const String &p : parts) {
			String l = p.strip_edges().to_lower();
			if (parts.size() > 1 && (l == "shift" || l == "ctrl" || l == "control" || l == "alt" || l == "meta" || l == "cmd")) {
				if (l == "shift") {
					ev->set_shift_pressed(true);
				} else if (l == "ctrl" || l == "control") {
					ev->set_ctrl_pressed(true);
				} else if (l == "alt") {
					ev->set_alt_pressed(true);
				} else {
					ev->set_meta_pressed(true);
				}
				continue;
			}
			k = find_keycode(p.strip_edges());
			if (k == Key::NONE && p.strip_edges().length() == 1) {
				k = find_keycode(p.strip_edges().to_upper());
			}
		}
		if (k == Key::NONE) {
			r_error = "unknown key " + spec + " (names as Godot writes them: W, Space, Escape, F2, Shift+F2...)";
			return Ref<InputEvent>();
		}
		ev->set_keycode(k);
		ev->set_physical_keycode(k);
		ev->set_pressed(p_pressed);
		String ks = keycode_get_string(k);
		if (ks.length() == 1) {
			ev->set_unicode(ev->is_shift_pressed() ? ks.to_upper()[0] : ks.to_lower()[0]);
		}
		return ev;
	}
	if (p_args.has("mouse_button")) {
		Variant b = p_args["mouse_button"];
		int idx = 1;
		if (b.get_type() == Variant::STRING) {
			String s = String(b).to_lower();
			idx = s == "right" ? 2 : s == "middle" ? 3 : s == "wheel_up" ? 4 : s == "wheel_down" ? 5 : 1;
		} else {
			idx = b;
		}
		Ref<InputEventMouseButton> ev;
		ev.instantiate();
		ev->set_button_index(MouseButton(idx));
		ev->set_pressed(p_pressed);
		if (p_pressed && idx <= 3) {
			ev->set_button_mask(mouse_button_to_mask(MouseButton(idx)));
		}
		Vector2 pos;
		if (p_args.has("position")) {
			Array a = _numbers(p_args["position"]);
			if (a.size() >= 2) {
				pos = Vector2(a[0], a[1]);
			}
		} else {
			pos = _root()->get_mouse_position();
		}
		ev->set_position(pos);
		ev->set_global_position(pos);
		return ev;
	}
	if (p_args.has("mouse_motion")) {
		Array a = _numbers(p_args["mouse_motion"]);
		Vector2 rel = a.size() >= 2 ? Vector2(a[0], a[1]) : Vector2();
		Ref<InputEventMouseMotion> ev;
		ev.instantiate();
		Vector2 pos = _root()->get_mouse_position();
		ev->set_position(pos);
		ev->set_global_position(pos);
		ev->set_relative(rel);
		ev->set_relative_screen_position(rel);
		return ev;
	}
	r_error = "say what to send: action, key, mouse_button or mouse_motion";
	return Ref<InputEvent>();
}

Dictionary AgentBridge::_monitors_now() const {
	Dictionary d;
	Performance *p = Performance::get_singleton();
	const double mb = 1048576.0;
	if (p) {
		d["fps"] = p->get_monitor(Performance::TIME_FPS);
		d["process_ms"] = Math::snapped(p->get_monitor(Performance::TIME_PROCESS) * 1000.0, 0.01);
		d["physics_ms"] = Math::snapped(p->get_monitor(Performance::TIME_PHYSICS_PROCESS) * 1000.0, 0.01);
		d["draw_calls"] = p->get_monitor(Performance::RENDER_TOTAL_DRAW_CALLS_IN_FRAME);
		d["primitives"] = p->get_monitor(Performance::RENDER_TOTAL_PRIMITIVES_IN_FRAME);
		d["objects_in_frame"] = p->get_monitor(Performance::RENDER_TOTAL_OBJECTS_IN_FRAME);
		d["nodes"] = p->get_monitor(Performance::OBJECT_NODE_COUNT);
		d["orphan_nodes"] = p->get_monitor(Performance::OBJECT_ORPHAN_NODE_COUNT);
		d["objects"] = p->get_monitor(Performance::OBJECT_COUNT);
		d["static_mem_mb"] = Math::snapped(p->get_monitor(Performance::MEMORY_STATIC) / mb, 0.1);
		d["pipeline_compilations_mesh"] = p->get_monitor(Performance::PIPELINE_COMPILATIONS_MESH);
		d["pipeline_compilations_surface"] = p->get_monitor(Performance::PIPELINE_COMPILATIONS_SURFACE);
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	d["video_mb"] = Math::snapped(rs->get_rendering_info(RSE::RENDERING_INFO_VIDEO_MEM_USED) / mb, 0.1);
	d["texture_mb"] = Math::snapped(rs->get_rendering_info(RSE::RENDERING_INFO_TEXTURE_MEM_USED) / mb, 0.1);
	d["buffer_mb"] = Math::snapped(rs->get_rendering_info(RSE::RENDERING_INFO_BUFFER_MEM_USED) / mb, 0.1);
	SceneTree *st = SceneTree::get_singleton();
	if (st) {
		Viewport *root = _root();
		d["window"] = to_json(root->get_visible_rect().size);
		d["scale_3d"] = root->get_scaling_3d_scale();
		d["paused"] = st->is_paused();
		d["suspended"] = st->is_suspended();
	}
	d["time_scale"] = Engine::get_singleton()->get_time_scale();
	d["frames_drawn"] = Engine::get_singleton()->get_frames_drawn();
	return d;
}

static Dictionary _stats(Vector<double> p_v) {
	Dictionary d;
	if (p_v.is_empty()) {
		return d;
	}
	p_v.sort();
	double sum = 0;
	for (double v : p_v) {
		sum += v;
	}
	d["mean"] = Math::snapped(sum / p_v.size(), 0.01);
	d["p50"] = Math::snapped(p_v[p_v.size() / 2], 0.01);
	d["p95"] = Math::snapped(p_v[MIN(p_v.size() - 1, int(p_v.size() * 0.95))], 0.01);
	d["max"] = Math::snapped(p_v[p_v.size() - 1], 0.01);
	return d;
}

void AgentBridge::_finish_monitors(Task &p_task) {
	Dictionary r;
	Dictionary d = _monitors_now();
	d["frames"] = p_task.frame_ms.size();
	d["frame_ms"] = _stats(p_task.frame_ms);
	d["gpu_ms"] = _stats(p_task.gpu_ms);
	d["cpu_render_ms"] = _stats(p_task.cpu_ms);
	if (p_task.passes) {
		RenderingServer::get_singleton()->set_frame_profiling_enabled(false);
		Array passes;
		int n = MAX(1, p_task.frame_ms.size());
		for (const String &k : p_task.pass_order) {
			Array e;
			e.push_back(k);
			e.push_back(Math::snapped(p_task.pass_sum[k] / n, 0.01));
			passes.push_back(e);
		}
		d["passes"] = passes;
		d["passes_note"] = "GPU ms per render pass in frame order (each the time since the entry before)";
	}
	r["data"] = d;
	_reply(p_task.req, r, p_task.log_from);
}

void AgentBridge::_finish_record(Task &p_task) {
	Engine::get_singleton()->set_time_scale(p_task.old_time_scale);
	Dictionary r;
	Dictionary d;
	d["dir"] = p_task.dir;
	d["frames"] = p_task.recorded;
	d["fps"] = p_task.fps;
	d["pattern"] = p_task.dir.path_join("f_%05d.jpg");
	r["data"] = d;
	// a contact sheet of up to 12 frames, evenly spread
	if (!p_task.thumbs.is_empty()) {
		int n = p_task.thumbs.size();
		int cols = MIN(4, n);
		int rows = (n + cols - 1) / cols;
		Ref<Image> t0 = p_task.thumbs[0];
		int tw = t0->get_width();
		int th = t0->get_height();
		Ref<Image> sheet = Image::create_empty(tw * cols, th * rows, false, Image::FORMAT_RGB8);
		for (int i = 0; i < n; i++) {
			Ref<Image> t = p_task.thumbs[i];
			if (t->get_format() != Image::FORMAT_RGB8) {
				t->convert(Image::FORMAT_RGB8);
			}
			sheet->blit_rect(t, Rect2i(0, 0, MIN(tw, t->get_width()), MIN(th, t->get_height())), Point2i((i % cols) * tw, (i / cols) * th));
		}
		sheet->save_jpg(p_task.dir.path_join("sheet.jpg"), 0.9);
		d["sheet"] = p_task.dir.path_join("sheet.jpg");
		r["data"] = d;
		Dictionary args;
		args["width"] = 1600;
		_add_image(r, sheet, args);
	}
	_reply(p_task.req, r, p_task.log_from);
}

void AgentBridge::_drain_game_queue() {
	if (draining) {
		return;
	}
	draining = true;
	// (only those here now: a call that arrives while one of these runs waits for the next frame)
	LocalVector<Waiting> calls;
	SWAP(calls, game_queue);
	for (const Waiting &w : calls) {
		_handle(w.req, w.op, w.args);
	}
	draining = false;
}

void AgentBridge::_on_process_frame() {
	_drain_game_queue(); // (before the tasks: a screenshot asked for since the last frame is taken in this one, as ever)
	// the live world's calls waiting for their turn, in the order they came
	for (uint32_t i = 0; i < live_queue.size();) {
		if (!_live_turn(live_queue[i].op, live_queue[i].args)) {
			i++;
			continue;
		}
		const Waiting w = live_queue[i];
		live_queue.remove_at(i);
		_handle(w.req, w.op, w.args);
	}
	// errors in the project's scripts reported to the editor (the instance's watchdog, the dock)
	Vector<String> errs;
	{
		MutexLock lock(log_mutex);
		errs = pending_script_errors;
		pending_script_errors.clear();
	}
	if (!errs.is_empty() && EngineDebugger::is_active()) {
		Array a;
		Dictionary d;
		d["kind"] = "script_error";
		d["lines"] = Variant(errs);
		a.push_back(d);
		_send("agent:event", a);
	}
	if (commands_dirty && EngineDebugger::is_active()) {
		commands_dirty = false;
		Array a;
		a.push_back(get_commands());
		_send("agent:commands", a);
	}

	if (tasks.is_empty()) {
		return;
	}
	SceneTree *st = SceneTree::get_singleton();
	RenderingServer *rs = RenderingServer::get_singleton();
	const uint64_t now = OS::get_singleton()->get_ticks_usec();
	for (List<Task>::Element *E = tasks.front(); E;) {
		List<Task>::Element *next = E->next();
		Task &t = E->get();
		bool done = false;
		switch (t.kind) {
			case Task::WAIT: {
				if (--t.frames_left <= 0) {
					Dictionary r = t.result;
					if (bool(t.args.get("shot", false))) {
						Dictionary s = _shot(t.args);
						for (const char *k : { "images", "saved", "save_error" }) {
							if (s.has(k)) {
								r[k] = s[k];
							}
						}
					}
					_reply(t.req, r, t.log_from);
					done = true;
				}
			} break;
			case Task::SHOT: {
				if (--t.frames_left <= 0) {
					Dictionary r = _shot(t.args);
					_shot_restore(t);
					if (t.result.has("isolate")) {
						r["isolate"] = t.result["isolate"];
					}
					_reply(t.req, r, t.log_from);
					done = true;
				}
			} break;
			case Task::INPUT: {
				if (t.frames_left > 0) {
					if (--t.frames_left == 0 && t.release.is_valid()) {
						Input::get_singleton()->parse_input_event(t.release);
						t.release.unref();
					}
				} else if (--t.after <= 0) {
					Dictionary r = t.result;
					if (bool(t.args.get("shot", false))) {
						Dictionary s = _shot(t.args);
						for (const char *k : { "images", "saved", "save_error" }) {
							if (s.has(k)) {
								r[k] = s[k];
							}
						}
					}
					_reply(t.req, r, t.log_from);
					done = true;
				}
			} break;
			case Task::MONITORS: {
				RID vp = _root()->get_viewport_rid();
				if (t.frames_left > 0) { // (warm-up: the measures switched on settle)
					t.frames_left--;
					t.last_usec = now;
					break;
				}
				t.frame_ms.push_back((now - t.last_usec) / 1000.0);
				t.last_usec = now;
				t.gpu_ms.push_back(rs->viewport_get_measured_render_time_gpu(vp));
				t.cpu_ms.push_back(rs->viewport_get_measured_render_time_cpu(vp));
				if (t.passes) {
					Vector<RenderingServerTypes::FrameProfileArea> prof = rs->get_frame_profile();
					double last = 0.0;
					for (const RenderingServerTypes::FrameProfileArea &a : prof) {
						if (!t.pass_sum.has(a.name)) {
							t.pass_sum[a.name] = 0.0;
							t.pass_order.push_back(a.name);
						}
						t.pass_sum[a.name] += a.gpu_msec - last;
						last = a.gpu_msec;
					}
				}
				if (t.frame_ms.size() >= t.frames_total) {
					_finish_monitors(t);
					done = true;
				}
			} break;
			case Task::RECORD: {
				double real_ms = (now - t.last_usec) / 1000.0;
				t.last_usec = now;
				Ref<Image> img = _root()->get_texture()->get_image();
				if (img.is_valid()) {
					Ref<Image> fit = image_fit(img, int(t.args.get("width", 960)));
					fit->save_jpg(t.dir.path_join(vformat("f_%05d.jpg", t.recorded)), 0.9);
					int every = MAX(1, t.frames_total / 12);
					if (t.recorded % every == 0 && t.thumbs.size() < 12) {
						Ref<Image> th = fit->duplicate();
						th->resize(400, MAX(1, int(400.0 * th->get_height() / th->get_width())));
						t.thumbs.push_back(th);
					}
					t.recorded++;
				}
				if (bool(t.args.get("fixed", true)) && real_ms > 0.5) {
					// (the game's clock stepped 1/fps a frame whatever a frame costs: motion keeps time in the clip)
					Engine::get_singleton()->set_time_scale(CLAMP((1000.0 / t.fps) / real_ms, 0.02, 8.0));
				}
				if (t.recorded >= t.frames_total) {
					_finish_record(t);
					done = true;
				}
			} break;
		}
		if (done) {
			tasks.erase(E);
		}
		E = next;
	}
}

void AgentBridge::_handle(int p_req, const String &p_op, const Dictionary &p_args) {
	const uint64_t log_from = get_log_cursor();
	_hook();
	SceneTree *st = SceneTree::get_singleton();
	if (!st) {
		_reply_error(p_req, "no scene tree yet", log_from);
		return;
	}
	String error;
	if (p_op == "hello") {
		Dictionary r;
		r["data"] = _hello_info();
		_reply(p_req, r, log_from);
		_send_hello();
	} else if (p_op == "screenshot") {
		Task t;
		t.kind = Task::SHOT;
		t.req = p_req;
		t.args = p_args;
		t.frames_left = int(p_args.get("frames", 1));
		t.log_from = log_from;
		if (p_args.has("camera") || p_args.has("isolate")) {
			if (!_shot_setup(t, error)) {
				_reply_error(p_req, error, log_from);
				return;
			}
			t.frames_left = MAX(t.frames_left, 2);
		}
		if (t.frames_left <= 0) {
			_reply(p_req, _shot(p_args), log_from);
		} else {
			tasks.push_back(t);
		}
	} else if (p_op == "eval") {
		if (p_args.has("code")) {
			bool async = false;
			Variant v = _run_code(p_args["code"], p_req, log_from, async, error);
			if (!error.is_empty()) {
				_reply_error(p_req, error, log_from);
			} else if (!async) {
				_reply(p_req, _value_result(v, p_args), log_from);
			}
			return;
		}
		Ref<Expression> e;
		e.instantiate();
		Vector<String> names = { "root", "scene", "tree", "camera" };
		Array inputs;
		inputs.push_back(_root());
		inputs.push_back(_scene());
		inputs.push_back(st);
		inputs.push_back(_root()->get_camera_3d());
		// (the engine's singletons and the root's children (autoloads, the scene) by name)
		List<Engine::Singleton> singles;
		Engine::get_singleton()->get_singletons(&singles);
		for (const Engine::Singleton &s : singles) {
			if (s.ptr && !names.has(s.name)) {
				names.push_back(s.name);
				inputs.push_back(s.ptr);
			}
		}
		for (int i = 0; i < st->get_root()->get_child_count(); i++) {
			Node *c = st->get_root()->get_child(i);
			String n = c->get_name();
			if (n.is_valid_ascii_identifier() && !names.has(n)) {
				names.push_back(n);
				inputs.push_back(c);
			}
		}
		if (e->parse(p_args.get("expr", ""), names) != OK) {
			_reply_error(p_req, e->get_error_text(), log_from);
			return;
		}
		Variant v = e->execute(inputs, _scene(), false);
		if (e->has_execute_failed()) {
			_reply_error(p_req, e->get_error_text(), log_from);
			return;
		}
		_reply(p_req, _value_result(v, p_args), log_from);
	} else if (p_op == "tree") {
		Node *n = _node(p_args.get("path", ""), error);
		if (!n) {
			_reply_error(p_req, error, log_from);
			return;
		}
		Dictionary r;
		r["data"] = describe_tree(n, p_args.get("depth", 3), p_args.get("max_lines", 300), p_args.get("props_in_tree", true));
		_reply(p_req, r, log_from);
	} else if (p_op == "find") {
		Node *n = _node(p_args.get("path", ""), error);
		if (!n) {
			_reply_error(p_req, error, log_from);
			return;
		}
		Dictionary r;
		r["data"] = find_nodes(n, p_args.get("name", ""), p_args.get("type", ""), p_args.get("group", ""), p_args.get("max", 200));
		_reply(p_req, r, log_from);
	} else if (p_op == "get" || p_op == "set" || p_op == "call") {
		Node *n = _node(p_args.get("path", ""), error);
		if (!n) {
			_reply_error(p_req, error, log_from);
			return;
		}
		Dictionary r;
		if (p_op == "get") {
			Dictionary d;
			d["node"] = String(n->get_path());
			d["class"] = n->get_class();
			d["values"] = get_props(n, p_args.get("props", Array()));
			r["data"] = d;
		} else if (p_op == "set") {
			Dictionary props = p_args.get("props", Dictionary());
			Array names;
			for (const KeyValue<Variant, Variant> &kv : props) {
				String name = kv.key;
				Vector<StringName> sub = NodePath(name).get_as_property_path().get_subnames();
				bool valid = false;
				Variant cur = n->get_indexed(sub, &valid);
				Variant v = parse_value(kv.value, cur);
				n->set_indexed(sub, v, &valid);
				if (!valid) {
					error += "can't set " + name + "; ";
				}
				names.push_back(name);
			}
			Dictionary d;
			d["node"] = String(n->get_path());
			d["values"] = get_props(n, names);
			if (!error.is_empty()) {
				d["error"] = error;
			}
			r["data"] = d;
		} else {
			String method = p_args.get("method", "");
			Array args = p_args.get("args", Array());
			if (!n->has_method(method)) {
				_reply_error(p_req, n->get_class() + " has no method " + method, log_from);
				return;
			}
			Variant v = n->callv(method, args);
			Object *o = v.get_validated_object();
			if (o && o->get_class_name() == StringName("GDScriptFunctionState")) {
				pending_async[p_req] = Vector<Variant>{ v };
				o->connect("completed", callable_mp(this, &AgentBridge::_async_done).bind(p_req, log_from), Object::CONNECT_ONE_SHOT);
				return;
			}
			r = _value_result(v, p_args);
		}
		_reply(p_req, r, log_from);
	} else if (p_op == "camera") {
		Dictionary d = _camera(p_args, error);
		if (!error.is_empty()) {
			_reply_error(p_req, error, log_from);
			return;
		}
		Task t;
		t.kind = Task::WAIT;
		t.req = p_req;
		t.args = p_args;
		t.frames_left = MAX(1, int(p_args.get("settle_frames", 2)));
		t.result["data"] = d;
		t.log_from = log_from;
		tasks.push_back(t);
	} else if (p_op == "input") {
		Ref<InputEvent> ev = _make_event(p_args, p_args.get("pressed", true), error);
		if (ev.is_null()) {
			_reply_error(p_req, error, log_from);
			return;
		}
		Input::get_singleton()->parse_input_event(ev);
		Task t;
		t.kind = Task::INPUT;
		t.req = p_req;
		t.args = p_args;
		t.log_from = log_from;
		bool one = p_args.has("mouse_motion") || p_args.has("pressed") || bool(p_args.get("keep", false));
		t.frames_left = one ? 0 : MAX(1, int(p_args.get("frames", 2)));
		if (!one) {
			t.release = _make_event(p_args, false, error);
		}
		t.after = MAX(1, int(p_args.get("after", 1)));
		Dictionary d;
		d["sent"] = ev->as_text();
		t.result["data"] = d;
		tasks.push_back(t);
	} else if (p_op == "wait") {
		Task t;
		t.kind = Task::WAIT;
		t.req = p_req;
		t.args = p_args;
		t.log_from = log_from;
		int frames = p_args.get("frames", 0);
		if (p_args.has("seconds")) {
			frames = MAX(frames, int(double(p_args["seconds"]) * MAX(1.0, double(Engine::get_singleton()->get_frames_per_second()))));
		}
		t.frames_left = MAX(1, frames);
		Dictionary d;
		d["frames"] = t.frames_left;
		t.result["data"] = d;
		tasks.push_back(t);
	} else if (p_op == "monitors") {
		int frames = p_args.get("frames", 0);
		if (frames <= 0) {
			Dictionary r;
			r["data"] = _monitors_now();
			_reply(p_req, r, log_from);
			return;
		}
		RenderingServer::get_singleton()->viewport_set_measure_render_time(_root()->get_viewport_rid(), true);
		Task t;
		t.kind = Task::MONITORS;
		t.req = p_req;
		t.args = p_args;
		t.log_from = log_from;
		t.frames_total = frames;
		t.frames_left = MAX(0, int(p_args.get("warmup", 6)));
		t.passes = p_args.get("passes", false);
		if (t.passes) {
			RenderingServer::get_singleton()->set_frame_profiling_enabled(true);
		}
		t.last_usec = OS::get_singleton()->get_ticks_usec();
		tasks.push_back(t);
	} else if (p_op == "record") {
		Task t;
		t.kind = Task::RECORD;
		t.req = p_req;
		t.args = p_args;
		t.log_from = log_from;
		t.fps = CLAMP(double(p_args.get("fps", 30.0)), 1.0, 120.0);
		t.frames_total = MAX(1, int(double(p_args.get("seconds", 3.0)) * t.fps));
		String name = p_args.get("name", "clip_" + itos(OS::get_singleton()->get_unix_time()));
		t.dir = ProjectSettings::get_singleton()->globalize_path("res://.scratch/agent_clips/" + name);
		DirAccess::make_dir_recursive_absolute(t.dir);
		t.old_time_scale = Engine::get_singleton()->get_time_scale();
		t.last_usec = OS::get_singleton()->get_ticks_usec();
		tasks.push_back(t);
	} else if (p_op == "log") {
		Dictionary r;
		Dictionary d;
		d["lines"] = get_log(uint64_t(int64_t(p_args.get("since", 0))), p_args.get("max", 200), p_args.get("errors_only", false));
		d["cursor"] = (int64_t)get_log_cursor();
		r["data"] = d;
		_reply(p_req, r, log_from);
	} else if (p_op == "commands") {
		Dictionary r;
		r["data"] = get_commands();
		_reply(p_req, r, log_from);
	} else if (p_op == "command") {
		String name = p_args.get("name", "");
		if (!commands.has(name)) {
			_reply_error(p_req, "no command " + name + " (game_commands lists them)", log_from);
			return;
		}
		Dictionary cargs = p_args.get("args", Dictionary());
		Variant v = commands[name].callable.call(cargs);
		Object *o = v.get_validated_object();
		if (o && o->get_class_name() == StringName("GDScriptFunctionState")) {
			pending_async[p_req] = Vector<Variant>{ v };
			o->connect("completed", callable_mp(this, &AgentBridge::_async_done).bind(p_req, log_from), Object::CONNECT_ONE_SHOT);
			return;
		}
		_reply(p_req, _value_result(v, cargs), log_from);
	} else if (p_op == "quit" && live) {
		_reply_error(p_req, "this is the live world in the editor: `world` op stop ends it", log_from);
	} else if (p_op == "quit") {
		Dictionary r;
		_reply(p_req, r, log_from);
		st->quit(int(p_args.get("code", 0)));
	} else {
		_reply_error(p_req, "unknown op " + p_op, log_from);
	}
}

// ------------------------------------------------------------------------------------------------------------------

void AgentBridge::_bind_methods() {
	ClassDB::bind_method(D_METHOD("register_command", "name", "callable", "description", "params"), &AgentBridge::register_command, DEFVAL(String()), DEFVAL(Dictionary()));
	ClassDB::bind_method(D_METHOD("unregister_command", "name"), &AgentBridge::unregister_command);
	ClassDB::bind_method(D_METHOD("has_command", "name"), &AgentBridge::has_command);
	ClassDB::bind_method(D_METHOD("get_commands"), &AgentBridge::get_commands);
	ClassDB::bind_method(D_METHOD("is_attached"), &AgentBridge::is_attached);
	ClassDB::bind_method(D_METHOD("live_attach", "viewport", "scene"), &AgentBridge::live_attach);
	ClassDB::bind_method(D_METHOD("live_detach"), &AgentBridge::live_detach);
	ClassDB::bind_method(D_METHOD("is_live"), &AgentBridge::is_live);
	ClassDB::bind_method(D_METHOD("current_scene"), &AgentBridge::current_scene);
	ClassDB::bind_method(D_METHOD("set_live_handler", "handler"), &AgentBridge::set_live_handler);
	ClassDB::bind_method(D_METHOD("set_live_gate", "gate"), &AgentBridge::set_live_gate);
	ClassDB::bind_method(D_METHOD("is_live_busy"), &AgentBridge::is_live_busy);
	ClassDB::bind_method(D_METHOD("watch_files"), &AgentBridge::watch_files);
	ClassDB::bind_method(D_METHOD("live_objects", "class"), &AgentBridge::live_objects);
	ClassDB::bind_method(D_METHOD("take_changed_files"), &AgentBridge::take_changed_files);
	ClassDB::bind_method(D_METHOD("release_camera"), &AgentBridge::release_camera);
	ClassDB::bind_method(D_METHOD("set_user_args", "args"), &AgentBridge::set_user_args);
	ClassDB::bind_method(D_METHOD("get_log_cursor"), &AgentBridge::get_log_cursor);
	ClassDB::bind_method(D_METHOD("get_log", "since", "max", "errors_only"), &AgentBridge::get_log, DEFVAL(0), DEFVAL(200), DEFVAL(false));
}

AgentBridge::AgentBridge() {
	singleton = this;
	print_handler.printfunc = _print_handler;
	print_handler.userdata = this;
	add_print_handler(&print_handler);
	error_handler.errfunc = _error_handler;
	error_handler.userdata = this;
	add_error_handler(&error_handler);
}

AgentBridge::~AgentBridge() {
	remove_print_handler(&print_handler);
	remove_error_handler(&error_handler);
	if (attached) {
		EngineDebugger::unregister_message_capture("agent");
	}
	singleton = nullptr;
}
