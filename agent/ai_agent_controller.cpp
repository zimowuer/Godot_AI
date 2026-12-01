#ifdef TOOLS_ENABLED

#include "ai_agent_controller.h"
#include "../common/ai_settings.h"
#include "../common/ai_code_text.h"

#include "../assets/ai_asset_service.h"
#include "ai_chat_store.h"
#include "ai_history_summarizer.h"
#include "../prompt/ai_knowledge.h"
#include "../common/ai_log.h"
#include "ai_project_memory.h"
#include "../providers/ai_credential_store.h"
#include "../providers/ai_provider_setup.h"
#include "../network/ai_web_requester.h"

#include "core/io/file_access.h"
#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/os/os.h"
#include "core/os/time.h"
#include "editor/editor_interface.h"
#include "editor/file_system/editor_file_system.h"
#include "scene/main/timer.h"

static const double STREAM_POLL_INTERVAL_SEC = 0.05;
static const int FALLBACK_CONTEXT_LENGTH = 8192;
static const int FALLBACK_MAX_OUTPUT_TOKENS = 4096;
static const int RUNTIME_FIX_MAX_SCRIPTS = 5;
static const int RUNTIME_FIX_MAX_SCRIPT_CHARS = 20000;

// An address may carry a key in its query string (Gemini did, a custom endpoint still can); never print it.
static String _redact_url_key(const String &p_url) {
	const int key_pos = p_url.find("key=");
	if (key_pos < 0) {
		return p_url;
	}
	int key_end = p_url.find("&", key_pos);
	if (key_end < 0) {
		key_end = p_url.length();
	}
	return p_url.left(key_pos + 4) + "****" + p_url.substr(key_end);
}

void AIAgentController::_bind_methods() {
	ClassDB::bind_method(D_METHOD("submit_user_message", "message", "raw_input"), &AIAgentController::submit_user_message);
	ClassDB::bind_method(D_METHOD("stop"), &AIAgentController::stop);
	ClassDB::bind_method(D_METHOD("execute_plan"), &AIAgentController::execute_plan);
	ClassDB::bind_method(D_METHOD("confirm_permission", "allowed"), &AIAgentController::confirm_permission);
	ClassDB::bind_method(D_METHOD("get_state"), &AIAgentController::get_state);
	ClassDB::bind_method(D_METHOD("is_busy"), &AIAgentController::is_busy);
	ClassDB::bind_method(D_METHOD("has_pending_plan"), &AIAgentController::has_pending_plan);
	ClassDB::bind_method(D_METHOD("get_last_run_report"), &AIAgentController::get_last_run_report);
	ClassDB::bind_method(D_METHOD("new_session"), &AIAgentController::new_session);
	ClassDB::bind_method(D_METHOD("reload_settings"), &AIAgentController::reload_settings);
	ClassDB::bind_method(D_METHOD("configure_provider", "provider_id", "model", "endpoint", "api_key"), &AIAgentController::configure_provider);
	ClassDB::bind_method(D_METHOD("set_auto_approve", "enabled"), &AIAgentController::set_auto_approve);
	ClassDB::bind_method(D_METHOD("set_tools_enabled", "enabled"), &AIAgentController::set_tools_enabled);
	ClassDB::bind_method(D_METHOD("set_pending_screenshot", "image_path"), &AIAgentController::set_pending_screenshot);

	ADD_SIGNAL(MethodInfo("state_changed", PropertyInfo(Variant::INT, "state")));
	ADD_SIGNAL(MethodInfo("notice", PropertyInfo(Variant::INT, "level"), PropertyInfo(Variant::STRING, "text")));
	// A request went out. show_content: the reply is meant to be read as it streams.
	ADD_SIGNAL(MethodInfo("request_started", PropertyInfo(Variant::BOOL, "show_content")));
	ADD_SIGNAL(MethodInfo("stream_delta", PropertyInfo(Variant::STRING, "text"), PropertyInfo(Variant::BOOL, "is_thinking")));
	// The request ended; outcome is an AIStreamClient::Outcome.
	ADD_SIGNAL(MethodInfo("request_finished", PropertyInfo(Variant::INT, "outcome")));
	// { text_segments, code_blocks, streamed, show_text, stopped }
	ADD_SIGNAL(MethodInfo("response_received", PropertyInfo(Variant::DICTIONARY, "response")));
	// { success, output, error, summary, code, response, checkpoint_id, compact }
	ADD_SIGNAL(MethodInfo("execution_finished", PropertyInfo(Variant::DICTIONARY, "report")));
	// { text_segments, steps, file }
	ADD_SIGNAL(MethodInfo("plan_ready", PropertyInfo(Variant::DICTIONARY, "plan")));
	// code: the code the question is about, whole; empty when it is about a tool call.
	ADD_SIGNAL(MethodInfo("permission_requested", PropertyInfo(Variant::STRING, "text"), PropertyInfo(Variant::STRING, "code")));
	ADD_SIGNAL(MethodInfo("session_changed"));
	// The model looked something up: `name(arguments)` and whether it worked.
	// kind is an AIToolSpec::Kind.
	ADD_SIGNAL(MethodInfo("tool_called", PropertyInfo(Variant::STRING, "call"), PropertyInfo(Variant::BOOL, "ok"), PropertyInfo(Variant::INT, "kind")));
	// Tools are about to change something for this message; the checkpoint to revert to.
	ADD_SIGNAL(MethodInfo("tools_checkpoint", PropertyInfo(Variant::INT, "checkpoint_id")));
	// { kind, mode, outcome, requests, retries, executions, executed_ok, error, response }
	ADD_SIGNAL(MethodInfo("run_finished", PropertyInfo(Variant::DICTIONARY, "report")));

	BIND_ENUM_CONSTANT(STATE_IDLE);
	BIND_ENUM_CONSTANT(STATE_STREAMING);
	BIND_ENUM_CONSTANT(STATE_AWAITING_PERMISSION);
	BIND_ENUM_CONSTANT(STATE_VERIFYING);
	BIND_ENUM_CONSTANT(STATE_WEB_REQUEST);
	BIND_ENUM_CONSTANT(NOTICE_INFO);
	BIND_ENUM_CONSTANT(NOTICE_SUCCESS);
	BIND_ENUM_CONSTANT(NOTICE_WARNING);
	BIND_ENUM_CONSTANT(NOTICE_ERROR);
}

// =============================================================================
// State machine
// =============================================================================

void AIAgentController::_set_state(State p_state) {
	if (state == p_state) {
		return;
	}
	state = p_state;
	emit_signal(SNAME("state_changed"), (int)state);
}

void AIAgentController::post_notice(NoticeLevel p_level, const String &p_text) {
	emit_signal(SNAME("notice"), (int)p_level, p_text);
}

void AIAgentController::_on_child_notice(int p_level, const String &p_text) {
	post_notice((NoticeLevel)p_level, p_text);
}

void AIAgentController::_begin_run(RunKind p_kind, const String &p_user_input) {
	run = Run();
	run_serial++;
	run.kind = p_kind;
	run.user_input = p_user_input;
}

void AIAgentController::_report_run(RunOutcome p_outcome) {
	Dictionary report;
	report["kind"] = (int)run.kind;
	report["outcome"] = (int)p_outcome;
	report["requests"] = run.requests;
	report["retries"] = run.retries;
	report["executions"] = run.executions;
	report["tool_calls"] = run.tool_calls;
	report["tool_edits"] = run.tool_edits;
	report["executed_ok"] = run.executions > 0 && run.last_execution_ok;
	report["error"] = run.last_error;
	report["response"] = run.response;
	last_run_report = report;
	run = Run();
	run_serial++;
	emit_signal(SNAME("run_finished"), report);
}

void AIAgentController::_end_run(RunOutcome p_outcome) {
	// A plan cannot continue past a step that was stopped or failed.
	if (p_outcome != OUTCOME_COMPLETED && plan.is_running()) {
		plan.stop();
		post_notice(NOTICE_ERROR, AI_L("⛔ Plan execution stopped at step ", "⛔ 计划在第 ") + itos(plan.get_step_index() + 1) + AI_L(".", " 步中止。"));
	}
	save_session();
	_report_run(p_outcome);
	_set_state(STATE_IDLE);
	AI_LOG("========== RUN FINISHED ==========");
}

bool AIAgentController::_stopped_meanwhile() {
	if (!run.stop_requested) {
		return false;
	_run_guard_return_false()
