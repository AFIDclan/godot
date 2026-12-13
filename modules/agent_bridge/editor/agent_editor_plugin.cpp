/**************************************************************************/
/*  agent_editor_plugin.cpp                                               */
/**************************************************************************/

#include "agent_editor_plugin.h"

#include "agent_dock.h"
#include "agent_mcp_server.h"

void AgentEditorPlugin::_notification(int p_what) {
	switch (p_what) {
		case NOTIFICATION_ENTER_TREE: {
			add_debugger_plugin(server->get_debugger_plugin());
		} break;
		case NOTIFICATION_EXIT_TREE: {
			remove_debugger_plugin(server->get_debugger_plugin());
		} break;
	}
}

AgentEditorPlugin::AgentEditorPlugin() {
	dock = memnew(AgentDock);
	add_dock(dock);
	server = memnew(AgentMCPServer);
	server->set_dock(dock);
	add_child(server);
}
