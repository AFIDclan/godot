/**************************************************************************/
/*  agent_editor_plugin.h                                                 */
/**************************************************************************/

#pragma once

#include "editor/plugins/editor_plugin.h"

class AgentDock;
class AgentMCPServer;

// The agent editor's glue: the MCP server, the Agents dock and the debugger plugin (the game side's messages).
class AgentEditorPlugin : public EditorPlugin {
	GDCLASS(AgentEditorPlugin, EditorPlugin);

	AgentMCPServer *server = nullptr;
	AgentDock *dock = nullptr;

protected:
	void _notification(int p_what);

public:
	virtual String get_plugin_name() const override { return "AgentBridge"; }

	AgentEditorPlugin();
};
