/**************************************************************************/
/*  register_types.cpp                                                    */
/**************************************************************************/

#include "register_types.h"

#include "agent_bridge.h"

#include "core/config/engine.h"
#include "core/object/class_db.h"

#ifdef TOOLS_ENABLED
#include "editor/agent_editor_plugin.h"
#include "editor/plugins/editor_plugin.h"
#endif

static AgentBridge *agent_bridge = nullptr;

void initialize_agent_bridge_module(ModuleInitializationLevel p_level) {
	if (p_level == MODULE_INITIALIZATION_LEVEL_SCENE) {
		GDREGISTER_CLASS(AgentBridge);
		agent_bridge = memnew(AgentBridge);
		Engine::get_singleton()->add_singleton(Engine::Singleton("AgentBridge", AgentBridge::get_singleton()));
		agent_bridge->initialize();
	}
#ifdef TOOLS_ENABLED
	if (p_level == MODULE_INITIALIZATION_LEVEL_EDITOR) {
		EditorPlugins::add_by_type<AgentEditorPlugin>();
	}
#endif
}

void uninitialize_agent_bridge_module(ModuleInitializationLevel p_level) {
	if (p_level == MODULE_INITIALIZATION_LEVEL_SCENE) {
		if (agent_bridge) {
			Engine::get_singleton()->remove_singleton("AgentBridge");
			memdelete(agent_bridge);
			agent_bridge = nullptr;
		}
	}
}
