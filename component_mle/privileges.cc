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
  @file component_mle/privileges.cc

  The privileges of privileges.h.
*/

#include "component_mle/privileges.h"

#include <cstring>

#include <mysql/components/component_implementation.h>
#include <mysql/components/services/dynamic_privilege.h>
#include <mysql/components/services/mysql_runtime_error_service.h>
#include <mysql/components/services/mysql_thd_attributes.h>
#include <mysql/components/services/security_context.h>
#include <mysqld_error.h>

extern REQUIRES_SERVICE_PLACEHOLDER(mysql_runtime_error);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_thd_attributes);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_thd_security_context);
extern REQUIRES_SERVICE_PLACEHOLDER(dynamic_privilege_register);
extern REQUIRES_SERVICE_PLACEHOLDER(global_grants_check);

namespace mle::component {

namespace {
/** CREATE_<LANGUAGE>_ROUTINE for each language name (D-3; exp design note
    63). CREATE_JS_ROUTINE is js_lang's too: LANGUAGE JS needs the same grant
    whichever component runs it. */
constexpr const char *kPrivileges[] = {"CREATE_JAVASCRIPT_ROUTINE", "CREATE_PYTHON_ROUTINE",
                                       "CREATE_JAVA_ROUTINE", "CREATE_JS_ROUTINE",
                                       "CREATE_CPYTHON_ROUTINE"};
/** js_lang's privilege: never unregistered by MLE (the server removes a
    dynamic privilege for every component that uses it). */
constexpr const char *kSharedPrivilege = "CREATE_JS_ROUTINE";

}  // namespace

const char *privilege_of(const Routine &r) {
  switch (r.language) {
    case kJavaScript:
      return kPrivileges[0];
    case kPython:
      return kPrivileges[1];
    case kJs:
      return kPrivileges[3];
    case kCPython:
      return kPrivileges[4];
    default:  // JAVA; and TEST (debug builds), which registers no privilege of its own
      return kPrivileges[2];
  }
}

bool register_privileges() {
  // An already registered privilege (js_lang's) registers as success.
  for (const char *p : kPrivileges)
    if (mysql_service_dynamic_privilege_register->register_privilege(
            p, strlen(p)))
      return true;
  return false;
}

void unregister_privileges() {
  for (const char *p : kPrivileges)
    if (strcmp(p, kSharedPrivilege) != 0)
      (void)mysql_service_dynamic_privilege_register->unregister_privilege(
        p, strlen(p));
}

bool has_global_privilege(MYSQL_THD thd, const char *privilege) {
  Security_context_handle sctx = nullptr;
  if (mysql_service_mysql_thd_security_context->get(thd, &sctx)) return false;
  return mysql_service_global_grants_check->has_global_grant(
      sctx, privilege, strlen(privilege));
}

bool check_create_privilege(MYSQL_THD thd, const Routine &routine) {
  mysql_cstring_with_length command{nullptr, 0};
  if (mysql_service_mysql_thd_attributes->get(thd, "sql_command", &command) ||
      command.str == nullptr) {
    // Cannot tell whether this is a CREATE: refuse (fail closed).
    my_error(ER_LANGUAGE_COMPONENT_INTERNAL, MYF(0));
    return false;
  }
  // sql_statement_names (mysqld.cc): SQLCOM_CREATE_SPFUNCTION is
  // "create_function" (a UDF is "create_udf").
  const std::string cmd(command.str, command.length);
  if (cmd != "create_procedure" && cmd != "create_function") return true;
  Security_context_handle sctx = nullptr;
  if (mysql_service_mysql_thd_security_context->get(thd, &sctx)) {
    my_error(ER_LANGUAGE_COMPONENT_INTERNAL, MYF(0));  // not a grant matter
    return false;
  }
  const char *privilege = privilege_of(routine);
  if (mysql_service_global_grants_check->has_global_grant(sctx, privilege,
                                                          strlen(privilege)))
    return true;
  my_error(ER_SPECIFIC_ACCESS_DENIED_ERROR, MYF(0), privilege);
  return false;
}

}  // namespace mle::component
