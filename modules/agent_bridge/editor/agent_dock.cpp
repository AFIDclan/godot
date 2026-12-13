/**************************************************************************/
/*  agent_dock.cpp                                                        */
/**************************************************************************/

#include "agent_dock.h"

#include "core/object/callable_mp.h"
#include "core/os/time.h"
#include "editor/themes/editor_scale.h"
#include "scene/gui/box_container.h"
#include "scene/gui/button.h"
#include "scene/gui/check_box.h"
#include "scene/gui/label.h"
#include "scene/gui/split_container.h"
#include "scene/gui/tree.h"
#include "scene/scene_string_names.h"

static constexpr int MAX_ROWS = 600;

void AgentDock::_notification(int p_what) {
	if (p_what == NOTIFICATION_THEME_CHANGED) {
		if (calls) {
			calls->queue_redraw();
		}
	}
}

int AgentDock::add_call(const String &p_agent, const String &p_tool, const String &p_args) {
	TreeItem *root = calls->get_root();
	TreeItem *it = calls->create_item(root);
	it->set_text(0, Time::get_singleton()->get_time_string_from_system());
	it->set_text(1, p_agent);
	it->set_text(2, p_tool);
	it->set_text(3, p_args);
	it->set_tooltip_text(3, p_args);
	it->set_text(4, "...");
	it->set_text(5, "running");
	it->set_custom_color(5, Color(1.0, 0.8, 0.3));
	int id = next_row++;
	rows[id] = it;
	row_order.push_back(id);
	total++;
	while (row_order.size() > MAX_ROWS) {
		int old = row_order.front()->get();
		row_order.pop_front();
		if (rows.has(old)) {
			memdelete(rows[old]);
			rows.erase(old);
		}
	}
	if (follow->is_pressed()) {
		calls->scroll_to_item(it);
	}
	return id;
}

void AgentDock::finish_call(int p_row, bool p_ok, double p_ms, const String &p_result) {
	if (!p_ok) {
		failed++;
	}
	if (!rows.has(p_row)) {
		return;
	}
	TreeItem *it = rows[p_row];
	it->set_text(4, p_ms < 10000 ? vformat("%d", int(p_ms)) : vformat("%.1f s", p_ms / 1000.0));
	String r = p_result.replace("\n", "  ");
	if (r.length() > 300) {
		r = r.substr(0, 300) + "...";
	}
	it->set_text(5, r);
	it->set_tooltip_text(5, p_result.substr(0, 4000));
	it->set_custom_color(5, p_ok ? Color(0.55, 0.9, 0.55) : Color(1.0, 0.45, 0.4));
	if (follow->is_pressed()) {
		calls->scroll_to_item(it);
	}
}

void AgentDock::set_status(const String &p_text) {
	status->set_text(p_text + vformat("   |   calls %d, failed %d", total, failed));
}

void AgentDock::set_instances(const Array &p_rows) {
	instances->clear();
	TreeItem *root = instances->create_item();
	for (const Variant &v : p_rows) {
		Array a = v;
		TreeItem *it = instances->create_item(root);
		for (int i = 0; i < MIN(a.size(), 6); i++) {
			it->set_text(i, a[i]);
			it->set_tooltip_text(i, a[i]);
		}
		String state = a.size() > 4 ? String(a[4]) : String();
		it->set_custom_color(4, state.begins_with("running") ? Color(0.55, 0.9, 0.55) : Color(0.7, 0.7, 0.7));
	}
}

void AgentDock::_clear() {
	calls->clear();
	calls->create_item();
	rows.clear();
	row_order.clear();
	total = 0;
	failed = 0;
}

AgentDock::AgentDock() {
	set_name(TTRC("Agents"));
	set_icon_name("Debug");
	set_default_slot(EditorDock::DOCK_SLOT_BOTTOM);
	set_available_layouts(EditorDock::DOCK_LAYOUT_HORIZONTAL | EditorDock::DOCK_LAYOUT_VERTICAL | EditorDock::DOCK_LAYOUT_FLOATING);

	VBoxContainer *vb = memnew(VBoxContainer);
	vb->set_anchors_and_offsets_preset(PRESET_FULL_RECT);
	add_child(vb);

	HBoxContainer *top = memnew(HBoxContainer);
	vb->add_child(top);
	status = memnew(Label);
	status->set_h_size_flags(SIZE_EXPAND_FILL);
	status->set_text_overrun_behavior(TextServer::OVERRUN_TRIM_ELLIPSIS);
	status->set_text("MCP server starting...");
	top->add_child(status);
	follow = memnew(CheckBox);
	follow->set_text(TTRC("Follow"));
	follow->set_pressed(true);
	top->add_child(follow);
	Button *clear = memnew(Button);
	clear->set_text(TTRC("Clear"));
	clear->connect(SceneStringName(pressed), callable_mp(this, &AgentDock::_clear));
	top->add_child(clear);

	HSplitContainer *split = memnew(HSplitContainer);
	split->set_v_size_flags(SIZE_EXPAND_FILL);
	vb->add_child(split);

	calls = memnew(Tree);
	calls->set_columns(6);
	calls->set_column_titles_visible(true);
	const char *titles[6] = { "Time", "Agent", "Tool", "Arguments", "ms", "Result" };
	const int widths[6] = { 70, 110, 130, 260, 55, 300 };
	for (int i = 0; i < 6; i++) {
		calls->set_column_title(i, TTRGET(titles[i]));
		calls->set_column_custom_minimum_width(i, widths[i] * EDSCALE);
		calls->set_column_expand(i, i == 3 || i == 5);
		calls->set_column_clip_content(i, true);
	}
	calls->set_hide_root(true);
	calls->create_item();
	calls->set_h_size_flags(SIZE_EXPAND_FILL);
	calls->set_stretch_ratio(3.0);
	calls->set_custom_minimum_size(Size2(0, 120 * EDSCALE));
	split->add_child(calls);

	instances = memnew(Tree);
	instances->set_columns(6);
	instances->set_column_titles_visible(true);
	const char *ititles[6] = { "Game", "Agent", "Scene", "pid", "State", "Notes" };
	for (int i = 0; i < 6; i++) {
		instances->set_column_title(i, TTRGET(ititles[i]));
		instances->set_column_expand(i, i == 2 || i == 5);
		instances->set_column_clip_content(i, true);
	}
	instances->set_hide_root(true);
	instances->set_h_size_flags(SIZE_EXPAND_FILL);
	instances->set_stretch_ratio(1.4);
	split->add_child(instances);
}
