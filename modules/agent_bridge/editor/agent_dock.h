/**************************************************************************/
/*  agent_dock.h                                                          */
/**************************************************************************/

#pragma once

#include "editor/docks/editor_dock.h"

class Label;
class Tree;
class TreeItem;
class CheckBox;

// The "Agents" dock: every MCP call as it happens (who, the tool, its arguments, time taken, the result or error),
// the agents' sessions and the game instances, so the user can watch the agents work.
class AgentDock : public EditorDock {
	GDCLASS(AgentDock, EditorDock);

	Label *status = nullptr;
	Tree *calls = nullptr;
	Tree *instances = nullptr;
	CheckBox *follow = nullptr;
	HashMap<int, TreeItem *> rows;
	List<int> row_order;
	int next_row = 1;
	int total = 0;
	int failed = 0;

	void _clear();

protected:
	void _notification(int p_what);

public:
	int add_call(const String &p_agent, const String &p_tool, const String &p_args);
	void finish_call(int p_row, bool p_ok, double p_ms, const String &p_result);
	void set_status(const String &p_text);
	void set_instances(const Array &p_rows); // [[id, agent, scene, pid, state, info], ...]

	AgentDock();
};
