#include "ai_settings.h"

#include "core/io/dir_access.h"
#include "core/io/file_access.h"

#ifdef TOOLS_ENABLED
#include "editor/settings/editor_settings.h"
#endif

namespace {

bool overridden = false;
Dictionary overrides;

// Mirror of every "ai_assistant/*" value, kept in user:// next to the editor
// settings. EditorSettings stays the primary store, but writing it can fail
// without anyone seeing why — its save() only prints an error — and an editor
// that cannot write its settings file (a phone install, a read-only config
// directory, a sandboxed editor) then loses every value on the next start:
// the dialog reopens on defaults and the user's input is gone. This copy is
// what the next start reads back.
Dictionary persisted;
bool persisted_loaded = false;

const char *PERSIST_DIR = "user://ai_assistant";
const char *PERSIST_PATH = "user://ai_assistant/settings.json";

void read_persisted() {
	if (persisted_loaded) {
		return;
	}
	persisted_loaded = true;

	if (!FileAccess::exists(PERSIST_PATH)) {
		return;
	}
	Ref<FileAccess> file = FileAccess::open(PERSIST_PATH, FileAccess::READ);
	if (file.is_null()) {
		ERR_PRINT("AI settings: could not read " + String(PERSIST_PATH) + ".");
		return;
	}
	const Variant data = file->get_var(false);
	if (data.get_type() != Variant::DICTIONARY) {
		ERR_PRINT("AI settings: " + String(PERSIST_PATH) + " does not hold a dictionary; using the editor's values.");
		return;
	}
	const Dictionary saved = data;
	for (const Variant *key = saved.next(nullptr); key; key = saved.next(key)) {
		const String name = *key;
		if (name.begins_with(AISettings::PREFIX)) {
			persisted[name] = saved[*key];
		}
	}

#ifdef TOOLS_ENABLED
	// The copy is what the user last confirmed, so it wins over whatever the
	// editor settings hold: defaults registered at startup, and values an
	// editor that could not save its settings file would otherwise lose.
	EditorSettings *es = EditorSettings::get_singleton();
	if (es) {
		for (const Variant *key = persisted.next(nullptr); key; key = persisted.next(key)) {
			es->set_setting(*key, persisted[*key]);
		}
	}
#endif
}

void write_persisted() {
	DirAccess::make_dir_recursive_absolute(PERSIST_DIR);
	Ref<FileAccess> file = FileAccess::open(PERSIST_PATH, FileAccess::WRITE);
	if (file.is_null()) {
		ERR_PRINT("AI settings: could not write " + String(PERSIST_PATH) + "; the settings will not survive a restart.");
		return;
	}
	file->store_var(persisted);
}

String full_name(const String &p_name) {
	return p_name.begins_with(AISettings::PREFIX) ? p_name : String(AISettings::PREFIX) + p_name;
}

} // namespace

void AISettings::set_overrides_for_tests(const Dictionary &p_values) {
	overrides.clear();
	for (const Variant *key = p_values.next(nullptr); key; key = p_values.next(key)) {
		overrides[full_name(*key)] = p_values[*key];
	}
	overridden = true;
}

void AISettings::clear_overrides_for_tests() {
	overrides.clear();
	overridden = false;
}

Dictionary AISettings::get_overrides_for_tests() {
	return overrides.duplicate();
}

bool AISettings::is_available() {
	if (overridden) {
		return true;
	}
#ifdef TOOLS_ENABLED
	return EditorSettings::get_singleton() != nullptr;
#else
	return false;
#endif
}

bool AISettings::has(const String &p_name) {
	if (overridden) {
		return overrides.has(full_name(p_name));
	}
	read_persisted();
	const String name = full_name(p_name);
#ifdef TOOLS_ENABLED
	EditorSettings *es = EditorSettings::get_singleton();
	if (es && es->has_setting(name)) {
		return true;
	}
#endif
	return persisted.has(name);
}

Variant AISettings::get(const String &p_name, const Variant &p_default) {
	if (overridden) {
		return overrides.get(full_name(p_name), p_default);
	}
	return get_editor(full_name(p_name), p_default);
}

void AISettings::set(const String &p_name, const Variant &p_value) {
	if (overridden) {
		overrides[full_name(p_name)] = p_value;
		return;
	}
	read_persisted();
	const String name = full_name(p_name);
#ifdef TOOLS_ENABLED
	if (EditorSettings *es = EditorSettings::get_singleton()) {
		es->set_setting(name, p_value);
	}
#endif
	// Written at once rather than on save(): the editor settings save can fail
	// silently, and a value the user confirmed should not depend on it.
	persisted[name] = p_value;
	write_persisted();
}

void AISettings::save() {
#ifdef TOOLS_ENABLED
	if (!overridden && EditorSettings::get_singleton()) {
		EditorSettings::save();
	}
#endif
	if (!overridden) {
		read_persisted();
		write_persisted();
	}
}

Variant AISettings::get_editor(const String &p_full_name, const Variant &p_default) {
	if (overridden) {
		return overrides.get(p_full_name, p_default);
	}
#ifdef TOOLS_ENABLED
	EditorSettings *es = EditorSettings::get_singleton();
	if (es && es->has_setting(p_full_name)) {
		return es->get_setting(p_full_name);
	}
#endif
	read_persisted();
	if (persisted.has(p_full_name)) {
		return persisted[p_full_name];
	}
	return p_default;
}
