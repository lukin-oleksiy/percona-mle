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
  @file component_mle/privileges.h

  The component's dynamic privileges: CREATE_<LANGUAGE>_ROUTINE for each
  language (D-3), registered at INSTALL, checked at CREATE FUNCTION and
  CREATE PROCEDURE; and the check of a global privilege.
*/

#ifndef MLE_COMPONENT_MLE_PRIVILEGES_H
#define MLE_COMPONENT_MLE_PRIVILEGES_H

#include "component_mle/component.h"
#include "component_mle/routine.h"

namespace mle::component {

/** CREATE FUNCTION/PROCEDURE needs CREATE_<LANGUAGE>_ROUTINE too;
    false after reporting the missing privilege. Other statements pass. */
bool check_create_privilege(MYSQL_THD thd, const Routine &routine);

/** The CREATE_<LANGUAGE>_ROUTINE privilege a routine's language needs. */
const char *privilege_of(const Routine &r);

/** CREATE_JAVASCRIPT_ROUTINE, CREATE_PYTHON_ROUTINE, CREATE_JAVA_ROUTINE,
    CREATE_JS_ROUTINE (shared with js_lang), CREATE_CPYTHON_ROUTINE. */
bool register_privileges();
void unregister_privileges();

/** Whether the session's account has a global (dynamic) privilege. */
bool has_global_privilege(MYSQL_THD thd, const char *privilege);

}  // namespace mle::component

#endif  // MLE_COMPONENT_MLE_PRIVILEGES_H
