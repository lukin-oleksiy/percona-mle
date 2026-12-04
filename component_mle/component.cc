/* Copyright (c) 2026 Percona LLC and/or its affiliates. All rights
   reserved.

   This program is free software; you can redistribute it and/or
   modify it under the terms of the GNU General Public License
   as published by the Free Software Foundation; version 2 of
   the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA */

/**
  @file component_mle/component.cc

  component_mle: stored programs in LANGUAGE JAVASCRIPT (Oracle MySQL MLE
  compatible), PYTHON and JAVA, run in MLE worker processes that a launcher
  started by this component provides. It is the host of the MLE worker
  protocol (docs/protocol.md): the MySQL side of the border. Next to Percona's V8
  LANGUAGE JS behind component_lang_router. Design: 11-phase4-component.md.

  Parts: the language services (here), routines (routine.cc: metadata,
  arguments, results), sessions (session.cc: a worker per session and
  principal, PREPARE/CALL/DROP, errors), the engine started at INSTALL
  (engine.cc), the mle.* sysvars (settings.cc) and the mle_* status
  variables (status.cc). UNINSTALL is refused while sessions that used MLE
  are connected.
*/

#define LOG_COMPONENT_TAG "mle"

#include <cstring>
#include <string>

#include <mysql/components/component_implementation.h>
#include <mysql/components/service_implementation.h>
#include <mysql/components/services/bits/stored_program_bits.h>
#include <mysql/components/services/component_status_var_service.h>
#include <mysql/components/services/component_sys_var_service.h>
#include <mysql/components/services/language_service.h>
#include <mysql/components/services/mysql_library.h>
#include <mysql/components/services/log_builtins.h>
#include <mysql/components/services/mysql_runtime_error_service.h>
#include <mysql/components/services/mysql_runtime_warning.h>
#include <mysql/components/services/mysql_stored_program.h>
#include <mysql/components/services/mysql_current_thread_reader.h>
#include <mysql/components/services/mysql_statement_service.h>
#include <mysql/components/services/mysql_string.h>
#include <mysql/components/services/mysql_system_variable.h>
#include <mysql/components/services/dynamic_privilege.h>
#include <mysql/components/services/mysql_thd_attributes.h>
#include <mysql/components/services/mysql_thd_kill_handler.h>
#include <mysql/components/services/udf_metadata.h>
#include <mysql/components/services/udf_registration.h>
#include <mysql/components/services/mysql_thd_store_service.h>
#include <mysql/components/services/security_context.h>
#include <mysql/components/util/event_tracking/event_tracking_authentication_consumer_helper.h>
#include <mysql/components/util/event_tracking/event_tracking_connection_consumer_helper.h>
#include <mysql/components/util/event_tracking/event_tracking_global_variable_consumer_helper.h>
#include <mysql/components/util/event_tracking/event_tracking_query_consumer_helper.h>
#include <mysqld_error.h>

#include "component_mle/component.h"
#include "component_mle/routine.h"
#include "component_mle/session.h"
#include "component_mle/privileges.h"

REQUIRES_SERVICE_PLACEHOLDER(mysql_runtime_error);
REQUIRES_SERVICE_PLACEHOLDER(mysql_runtime_warning);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stored_program_metadata_query);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stored_program_import_metadata_query);
REQUIRES_SERVICE_PLACEHOLDER(mysql_library);
REQUIRES_SERVICE_PLACEHOLDER(component_sys_variable_register);
REQUIRES_SERVICE_PLACEHOLDER(component_sys_variable_unregister);
REQUIRES_SERVICE_PLACEHOLDER(mysql_system_variable_reader);
REQUIRES_SERVICE_PLACEHOLDER(status_variable_registration);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stored_program_argument_metadata_query);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stored_program_return_metadata_query);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stored_program_runtime_argument_int);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stored_program_runtime_argument_unsigned_int);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stored_program_runtime_argument_float);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stored_program_runtime_argument_string);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stored_program_runtime_argument_string_charset);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stored_program_runtime_argument_null);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stored_program_runtime_argument_timestamp);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stored_program_return_value_timestamp);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stored_program_return_value_int);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stored_program_return_value_unsigned_int);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stored_program_return_value_float);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stored_program_return_value_string);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stored_program_return_value_string_charset);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stored_program_return_value_null);
REQUIRES_SERVICE_PLACEHOLDER(mysql_charset);
REQUIRES_SERVICE_PLACEHOLDER(mysql_current_thread_reader);
REQUIRES_SERVICE_PLACEHOLDER(mysql_thd_store);
REQUIRES_SERVICE_PLACEHOLDER(mysql_thd_attributes);
REQUIRES_SERVICE_PLACEHOLDER(mysql_string_factory);
REQUIRES_SERVICE_PLACEHOLDER(mysql_string_converter);
REQUIRES_SERVICE_PLACEHOLDER(mysql_thd_security_context);
REQUIRES_SERVICE_PLACEHOLDER(mysql_security_context_options);
REQUIRES_SERVICE_PLACEHOLDER(mysql_security_context_factory);
REQUIRES_SERVICE_PLACEHOLDER(mysql_account_database_security_context_lookup);
REQUIRES_SERVICE_PLACEHOLDER(mysql_thd_kill_handler);
REQUIRES_SERVICE_PLACEHOLDER(dynamic_privilege_register);
REQUIRES_SERVICE_PLACEHOLDER(global_grants_check);
REQUIRES_SERVICE_PLACEHOLDER(udf_registration);
REQUIRES_SERVICE_PLACEHOLDER(mysql_udf_metadata);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_factory);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_execute);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_execute_direct);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_bind);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_result);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_resultset_metadata);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_metadata);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_diagnostics);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_attributes);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_get_string);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_get_integer);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_get_double);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_get_unsigned_integer);
REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_get_time);
REQUIRES_SERVICE_PLACEHOLDER(log_builtins);
REQUIRES_SERVICE_PLACEHOLDER(log_builtins_string);

/* Used by the LogComponentErr macro. */
SERVICE_TYPE(log_builtins) *log_bi = nullptr;
SERVICE_TYPE(log_builtins_string) *log_bs = nullptr;

namespace mle::component {

void log_info(const std::string &message) {
  if (log_bi == nullptr) return;
  LogComponentErr(INFORMATION_LEVEL, ER_LANGUAGE_COMPONENT_INFO,
                  message.c_str());
}

void log_warning(const std::string &message) {
  if (log_bi == nullptr) return;
  LogComponentErr(WARNING_LEVEL, ER_LANGUAGE_COMPONENT_WARNING,
                  message.c_str());
}

void log_error(const std::string &message) {
  if (log_bi == nullptr) return;
  LogComponentErr(ERROR_LEVEL, ER_LANGUAGE_COMPONENT_ERROR, message.c_str());
}

namespace {

void report(const std::string &message) {
  my_error(ER_LANGUAGE_COMPONENT, MYF(0), message.c_str());
}

/** Exceptions must not cross the service boundary into the server (C
    callers): a failure is an error of the statement. */
template <typename F>
bool guarded(F &&f) {
  try {
    return f();
  } catch (const std::bad_alloc &) {
    log_error("Out of memory in the mle component.");
  } catch (const std::exception &e) {
    log_error(std::string("Unexpected error in the mle component: ") + e.what());
  } catch (...) {
    log_error("Unexpected error in the mle component.");
  }
  my_error(ER_LANGUAGE_COMPONENT_INTERNAL, MYF(0));
  return true;
}

Routine *routine_of(external_program_handle h) {
  return reinterpret_cast<Routine *>(h);
}

class Services {
 public:
  /* external_program_capability_query */
  static DEFINE_BOOL_METHOD(get, (const char *capability, char *property,
                                  void *value)) {
    if (strcmp(capability, "supports_language") != 0) {
      report("Unknown capability request from the mle component.");
      return true;
    }
    *static_cast<bool *>(value) =
        (language_bit(property) & enabled_languages()) != 0;
    return false;
  }

  /* external_program_execution */

  /** A routine enters a session's routine cache (or CREATE checks it):
      metadata, parameter names and types are checked here. */
  static DEFINE_BOOL_METHOD(init, (stored_program_handle sp,
                                   stored_program_statement_handle,
                                   external_program_handle *lang_sp)) {
    return guarded([&]() -> bool {
      Routine *routine = Routine::create(sp);
      if (routine == nullptr) return true;
      (routine->is_function() ? g_counters.functions : g_counters.procedures)++;
      raise_max(g_counters.program_bytes_max,
                static_cast<long>(routine->prepare.source.size()));
      *lang_sp = reinterpret_cast<external_program_handle>(routine);
      return false;
    });
  }

  /** The routine leaves the cache: the session's workers drop it. This
      server passes no THD (sp_head's destructor); the cache is freed on its
      own session's thread, so the current session is the one that cached it. */
  static DEFINE_BOOL_METHOD(deinit, (MYSQL_THD thd, external_program_handle lang_sp,
                                     stored_program_handle)) {
    return guarded([&]() -> bool {
      if (lang_sp == nullptr) return false;
      Routine *routine = routine_of(lang_sp);
      Session *session = thd != nullptr ? Session::of(thd) : Session::current(false);
      if (session != nullptr) session->forget(*routine);
      (routine->is_function() ? g_counters.functions : g_counters.procedures)--;
      Routine::destroy(routine);
      return false;
    });
  }

  /** A routine of a language that mle.languages no longer lists is refused, also one that a
      session's cache still holds from before the change (two atomic loads per call). */
  static bool disabled(const Routine &routine) {
    if ((routine.language & mle::component::enabled_languages()) != 0) return false;
    my_error(ER_LANGUAGE_COMPONENT_UNSUPPORTED_LANGUAGE, MYF(0),
             mle::component::language_names(routine.language).c_str());
    return true;
  }

  /** CREATE, and when a routine enters the cache: the worker of the
      current principal compiles it (syntax errors fail the CREATE). */
  static DEFINE_BOOL_METHOD(parse, (external_program_handle lang_sp,
                                    stored_program_statement_handle)) {
    return guarded([&]() -> bool {
      Session *session = Session::current(true);
      if (session == nullptr) {
        my_error(ER_LANGUAGE_COMPONENT_INTERNAL, MYF(0));
        return true;
      }
      Routine &routine = *routine_of(lang_sp);
      return disabled(routine) || !session->parse(routine);
    });
  }

  static DEFINE_BOOL_METHOD(execute, (external_program_handle lang_sp,
                                      stored_program_statement_handle)) {
    return guarded([&]() -> bool {
      Session *session = Session::current(true);
      if (session == nullptr) {
        my_error(ER_LANGUAGE_COMPONENT_INTERNAL, MYF(0));
        return true;
      }
      Routine &routine = *routine_of(lang_sp);
      return disabled(routine) || !session->execute(routine);
    });
  }
};

/** Starts the engine at INSTALL; a failure fails the INSTALL. */
bool start_engine() {
  std::string error, info;
  if (!engine_start(current_settings(), &error, &info)) {
    log_error("Cannot install: " + error);
    report("MLE: cannot install the component: " + error);
    return true;
  }
  log_info(info);
  return false;
}

mysql_service_status_t init() {
  log_bi = mysql_service_log_builtins;
  log_bs = mysql_service_log_builtins_string;
  if (register_settings() || register_status() || Session::register_slot() ||
      register_privileges() || register_udfs() || start_engine()) {
    engine_stop();
    (void)unregister_udfs();
    unregister_privileges();
    Session::unregister_slot();
    unregister_status();
    unregister_settings();
    log_bi = nullptr;
    log_bs = nullptr;
    return 1;
  }
  return 0;
}

mysql_service_status_t deinit() {
  /* Routine handles live in the sessions' SP caches until the sessions end
     (or the routines are dropped or altered). No new one can appear here:
     the server does not unload a component whose services are in use. */
  /* Sessions that used MLE keep their state in a thd_store slot, which
     the server does not free once the slot is unregistered: refuse until
     they disconnect (as js_lang). */
  /* The UDFs first (a running UDF keeps its registration: refuse, try
     later): mle_set_session_state() creates sessions, so none can appear
     between the check below and the slot's unregistration. */
  if (unregister_udfs()) {
    (void)register_udfs();  // those that did unregister: all stay or none
    my_error(ER_LANGUAGE_COMPONENT_CANNOT_UNINSTALL, MYF(0));
    return 1;
  }
  if (g_counters.functions + g_counters.procedures > 0 || Session::count() > 0) {
    (void)register_udfs();
    my_error(ER_LANGUAGE_COMPONENT_CANNOT_UNINSTALL, MYF(0));
    return 1;
  }
  engine_stop();
  unregister_privileges();
  Session::unregister_slot();
  unregister_status();
  unregister_settings();
  log_info("Engine stopped; component uninstalled.");
  log_bi = nullptr;
  log_bs = nullptr;
  return 0;
}

}  // namespace
}  // namespace mle::component

using mle::component::Services;

// clang-format off
/** CREATE LIBRARY (Phase 6, 14 §2): a syntax check in the account's worker;
    nothing runs. */
class Libraries {
 public:
  static DEFINE_BOOL_METHOD(is_language_supported,
                            (mysql_cstring_with_length language, bool *result)) {
    *result = (mle::component::language_bit({language.str, language.length}) &
               mle::component::enabled_languages()) != 0;
    return false;
  }

  static DEFINE_BOOL_METHOD(parse, (mysql_cstring_with_length name,
                                    mysql_cstring_with_length language,
                                    mysql_cstring_with_length body)) {
    bool ok = false;
    return parse_ext(name, language, body, false, &ok);
  }

  static DEFINE_BOOL_METHOD(parse_ext, (mysql_cstring_with_length name,
                                        mysql_cstring_with_length language,
                                        mysql_cstring_with_length body,
                                        bool is_binary, bool *result)) {
    return mle::component::guarded([&]() -> bool {
      *result = false;
      const unsigned bit = mle::component::language_bit({language.str, language.length});
      if ((bit & mle::component::enabled_languages()) == 0) {
        my_error(ER_LANGUAGE_COMPONENT_UNSUPPORTED_LANGUAGE, MYF(0),
                 std::string(language.str, language.length).c_str());
        return true;
      }
      if (is_binary) {
        my_error(ER_LANGUAGE_COMPONENT, MYF(0),
                 "MLE> Libraries are source code (WebAssembly is not supported).");
        return true;
      }
      mle::component::Session *s = mle::component::Session::current(true);
      if (s == nullptr) {
        my_error(ER_LANGUAGE_COMPONENT_INTERNAL, MYF(0));  // not without an error (MVP review COMP-10)
        return true;
      }
      if (!s->parse_library(bit, std::string(name.str, name.length),
                            std::string(body.str == nullptr ? "" : body.str, body.length)))
        return true;
      *result = true;
      return false;
    });
  }
};

/* COM_CHANGE_USER: the session's MLE state belonged to the old account.
   DROP USER / RENAME USER (the event names the account dropped or renamed
   away): that account's kept workers go, and the workers sessions hold for
   it are retired before their next top-level request. The end of a
   statement, before it reports success: the library epoch changes if the
   statement's command can change a library, a routine or a right (protocol
   §9.10), and a command that creates an account (CREATE USER, CREATE ROLE,
   RENAME USER: the server names no created account) retires the workers
   that recorded at their start an account of their principal that did not
   exist (protocol §1, Appendix A). A change of a global variable changes
   the epoch too. */
// The server's classes (declared in its headers): not in the API documentation.
/// @cond SERVER_CLASSES
namespace Event_tracking_implementation {
mysql_event_tracking_connection_subclass_t
    Event_tracking_connection_implementation::filtered_sub_events =
        (EVENT_TRACKING_CONNECTION_ALL) &  // the macro has no parentheses
        ~EVENT_TRACKING_CONNECTION_CHANGE_USER;

bool Event_tracking_connection_implementation::callback(
    const mysql_event_tracking_connection_data *) {
  try {  // no exception into the server, no error for the statement
    if (mle::component::Session *s = mle::component::Session::current(false))
      s->account_changed();
  } catch (...) {
  }
  return false;
}

mysql_event_tracking_authentication_subclass_t
    Event_tracking_authentication_implementation::filtered_sub_events =
        (EVENT_TRACKING_AUTHENTICATION_ALL) &
        ~(EVENT_TRACKING_AUTHENTICATION_AUTHID_DROP |
          EVENT_TRACKING_AUTHENTICATION_AUTHID_RENAME);

bool Event_tracking_authentication_implementation::callback(
    const mysql_event_tracking_authentication_data *data) {
  try {
    if (data->status == 0)
      mle::component::engine_forget_account(mle::component::account_key(
          {data->user.str == nullptr ? "" : data->user.str, data->user.length},
          {data->host.str == nullptr ? "" : data->host.str, data->host.length}));
  } catch (...) {
  }
  return false;
}

mysql_event_tracking_query_subclass_t
    Event_tracking_query_implementation::filtered_sub_events =
        (EVENT_TRACKING_QUERY_ALL) &
        ~(EVENT_TRACKING_QUERY_STATUS_END |
          EVENT_TRACKING_QUERY_NESTED_STATUS_END);

bool Event_tracking_query_implementation::callback(
    const mysql_event_tracking_query_data *data) {
  // Whether the statement failed or not: one that fails may have changed
  // something before. Nothing may throw into the server (as the other
  // callbacks; MVP review COMP-8).
  try {
    mle::component::statement_ended(data->sql_command);
  } catch (...) {
  }
  return false;
}

mysql_event_tracking_global_variable_subclass_t
    Event_tracking_global_variable_implementation::filtered_sub_events =
        (EVENT_TRACKING_GLOBAL_VARIABLE_ALL) &
        ~EVENT_TRACKING_GLOBAL_VARIABLE_SET;

bool Event_tracking_global_variable_implementation::callback(
    const mysql_event_tracking_global_variable_data *) {
  // Rights can depend on global variables (mandatory_roles,
  // activate_all_roles_on_login, partial_revokes).
  mle::component::library_epoch_changed();
  return false;
}
}  // namespace Event_tracking_implementation
/// @endcond

IMPLEMENTS_SERVICE_EVENT_TRACKING_CONNECTION(mle);
IMPLEMENTS_SERVICE_EVENT_TRACKING_AUTHENTICATION(mle);
IMPLEMENTS_SERVICE_EVENT_TRACKING_QUERY(mle);
IMPLEMENTS_SERVICE_EVENT_TRACKING_GLOBAL_VARIABLE(mle);

BEGIN_SERVICE_IMPLEMENTATION(mle, external_program_capability_query)
  Services::get,
END_SERVICE_IMPLEMENTATION();

BEGIN_SERVICE_IMPLEMENTATION(mle, external_program_execution)
  Services::init,
  Services::deinit,
  Services::parse,
  Services::execute,
END_SERVICE_IMPLEMENTATION();

BEGIN_SERVICE_IMPLEMENTATION(mle, external_library)
  Libraries::is_language_supported,
  Libraries::parse,
END_SERVICE_IMPLEMENTATION();

BEGIN_SERVICE_IMPLEMENTATION(mle, external_library_ext)
  Libraries::parse_ext,
END_SERVICE_IMPLEMENTATION();

BEGIN_COMPONENT_PROVIDES(mle)
  PROVIDES_SERVICE(mle, external_program_capability_query),
  PROVIDES_SERVICE(mle, external_program_execution),
  PROVIDES_SERVICE(mle, external_library),
  PROVIDES_SERVICE(mle, external_library_ext),
  PROVIDES_SERVICE_EVENT_TRACKING_CONNECTION(mle),
  PROVIDES_SERVICE_EVENT_TRACKING_AUTHENTICATION(mle),
  PROVIDES_SERVICE_EVENT_TRACKING_QUERY(mle),
  PROVIDES_SERVICE_EVENT_TRACKING_GLOBAL_VARIABLE(mle),
END_COMPONENT_PROVIDES();

BEGIN_COMPONENT_REQUIRES(mle)
  REQUIRES_SERVICE(mysql_runtime_error),
  REQUIRES_SERVICE(mysql_runtime_warning),
  REQUIRES_SERVICE(mysql_stored_program_metadata_query),
  REQUIRES_SERVICE(mysql_stored_program_import_metadata_query),
  REQUIRES_SERVICE(mysql_library),
  REQUIRES_SERVICE(component_sys_variable_register),
  REQUIRES_SERVICE(component_sys_variable_unregister),
  REQUIRES_SERVICE(mysql_system_variable_reader),
  REQUIRES_SERVICE(status_variable_registration),
  REQUIRES_SERVICE(mysql_stored_program_argument_metadata_query),
  REQUIRES_SERVICE(mysql_stored_program_return_metadata_query),
  REQUIRES_SERVICE(mysql_stored_program_runtime_argument_int),
  REQUIRES_SERVICE(mysql_stored_program_runtime_argument_unsigned_int),
  REQUIRES_SERVICE(mysql_stored_program_runtime_argument_float),
  REQUIRES_SERVICE(mysql_stored_program_runtime_argument_string),
  REQUIRES_SERVICE(mysql_stored_program_runtime_argument_string_charset),
  REQUIRES_SERVICE(mysql_stored_program_runtime_argument_null),
  REQUIRES_SERVICE(mysql_stored_program_runtime_argument_timestamp),
  REQUIRES_SERVICE(mysql_stored_program_return_value_timestamp),
  REQUIRES_SERVICE(mysql_stored_program_return_value_int),
  REQUIRES_SERVICE(mysql_stored_program_return_value_unsigned_int),
  REQUIRES_SERVICE(mysql_stored_program_return_value_float),
  REQUIRES_SERVICE(mysql_stored_program_return_value_string),
  REQUIRES_SERVICE(mysql_stored_program_return_value_string_charset),
  REQUIRES_SERVICE(mysql_stored_program_return_value_null),
  REQUIRES_SERVICE(mysql_charset),
  REQUIRES_SERVICE(mysql_current_thread_reader),
  REQUIRES_SERVICE(mysql_thd_store),
  REQUIRES_SERVICE(mysql_thd_attributes),
  REQUIRES_SERVICE(mysql_string_factory),
  REQUIRES_SERVICE(mysql_string_converter),
  REQUIRES_SERVICE(mysql_thd_security_context),
  REQUIRES_SERVICE(mysql_security_context_options),
  REQUIRES_SERVICE(mysql_security_context_factory),
  REQUIRES_SERVICE(mysql_account_database_security_context_lookup),
  REQUIRES_SERVICE(mysql_thd_kill_handler),
  REQUIRES_SERVICE(dynamic_privilege_register),
  REQUIRES_SERVICE(global_grants_check),
  REQUIRES_SERVICE(udf_registration),
  REQUIRES_SERVICE(mysql_udf_metadata),
  REQUIRES_SERVICE(mysql_stmt_factory),
  REQUIRES_SERVICE(mysql_stmt_execute),
  REQUIRES_SERVICE(mysql_stmt_execute_direct),
  REQUIRES_SERVICE(mysql_stmt_bind),
  REQUIRES_SERVICE(mysql_stmt_result),
  REQUIRES_SERVICE(mysql_stmt_resultset_metadata),
  REQUIRES_SERVICE(mysql_stmt_metadata),
  REQUIRES_SERVICE(mysql_stmt_diagnostics),
  REQUIRES_SERVICE(mysql_stmt_attributes),
  REQUIRES_SERVICE(mysql_stmt_get_string),
  REQUIRES_SERVICE(mysql_stmt_get_integer),
  REQUIRES_SERVICE(mysql_stmt_get_double),
  REQUIRES_SERVICE(mysql_stmt_get_unsigned_integer),
  REQUIRES_SERVICE(mysql_stmt_get_time),
  REQUIRES_SERVICE(log_builtins),
  REQUIRES_SERVICE(log_builtins_string),
END_COMPONENT_REQUIRES();

BEGIN_COMPONENT_METADATA(mle)
  METADATA("mysql.author", "Percona Corporation"),
  METADATA("mysql.license", "GPL"),
END_COMPONENT_METADATA();

DECLARE_COMPONENT(mle, "mle")
  mle::component::init,
  mle::component::deinit,
END_DECLARE_COMPONENT();

DECLARE_LIBRARY_COMPONENTS
  &COMPONENT_REF(mle)
END_DECLARE_LIBRARY_COMPONENTS
// clang-format on
