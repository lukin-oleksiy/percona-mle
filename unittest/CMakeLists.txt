# Copyright (c) 2026 Percona LLC and/or its affiliates. All rights reserved.
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; version 2 of the License.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software
# Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA

# GoogleTest from the server build (cmake/server.cmake).
OPTION(MLE_WITH_UNIT_TESTS "Build the MLE unit tests (GoogleTest of the server build)" ON)
IF(NOT MLE_WITH_UNIT_TESTS)
  RETURN()
ENDIF()
IF(NOT MLE_GTEST_LIB OR NOT MLE_GTEST_MAIN_LIB OR NOT MLE_GMOCK_LIB)
  MESSAGE(FATAL_ERROR "No GoogleTest libraries in ${MYSQL_BUILD_DIR}; build the server "
    "with its unit tests, or configure with -DMLE_WITH_UNIT_TESTS=OFF")
ENDIF()
INCLUDE_DIRECTORIES(SYSTEM ${MLE_GTEST_INCLUDE_DIRS})
FIND_PACKAGE(Threads REQUIRED)

SET(MLE_TESTS
  codec
  codec_fuzz
  launcher
  java_worker
  worker_protocol
  polyglot_worker
  worker_failures
  body_forms
  )

FOREACH(test ${MLE_TESTS})
  MYSQL_ADD_EXECUTABLE(mle_${test}-t ${test}-t.cc
    ADD_TEST mle_${test}
    LINK_LIBRARIES mle_host ${MLE_GMOCK_LIB} ${MLE_GTEST_MAIN_LIB} ${MLE_GTEST_LIB} Threads::Threads
    )
ENDFOREACH()

# component_mle's parts without MySQL dependencies: the rule for accounts
# that change (protocol §1) and the time zones of TIMESTAMP values
# (protocol Appendix A).
MYSQL_ADD_EXECUTABLE(mle_accounts-t accounts-t.cc
  ${PROJECT_SOURCE_DIR}/component/accounts.cc
  ADD_TEST mle_accounts
  LINK_LIBRARIES ${MLE_GMOCK_LIB} ${MLE_GTEST_MAIN_LIB} ${MLE_GTEST_LIB} Threads::Threads
  )
TARGET_INCLUDE_DIRECTORIES(mle_accounts-t PRIVATE ${PROJECT_SOURCE_DIR}/component)
MYSQL_ADD_EXECUTABLE(mle_time_zone-t time_zone-t.cc
  ${PROJECT_SOURCE_DIR}/component/time_zone.cc
  ADD_TEST mle_time_zone
  LINK_LIBRARIES mle_host ${MLE_GMOCK_LIB} ${MLE_GTEST_MAIN_LIB} ${MLE_GTEST_LIB} Threads::Threads
  )
TARGET_INCLUDE_DIRECTORIES(mle_time_zone-t PRIVATE ${PROJECT_SOURCE_DIR}/component)
# The zone files' reader (include/mle/tzif.hpp) against glibc, every zone of this system.
MYSQL_ADD_EXECUTABLE(mle_tzif-t tzif-t.cc
  ADD_TEST mle_tzif
  LINK_LIBRARIES mle_host ${MLE_GMOCK_LIB} ${MLE_GTEST_MAIN_LIB} ${MLE_GTEST_LIB} Threads::Threads
  )

# A minimal worker (no GraalVM) for the launcher tests.
MYSQL_ADD_EXECUTABLE(mle_test_worker mle_test_worker.cc
  LINK_LIBRARIES mle_host
  SKIP_INSTALL
  )
TARGET_COMPILE_DEFINITIONS(mle_launcher-t PRIVATE
  MLE_LAUNCHER_EXE="$<TARGET_FILE:mle_launcher>"
  MLE_TEST_WORKER_EXE="$<TARGET_FILE:mle_test_worker>"
  )
ADD_DEPENDENCIES(mle_launcher-t mle_launcher mle_test_worker)
# The launcher's cgroup code, for a test of a leaf named with the caller's own pid (MVP review HOST-5).
TARGET_SOURCES(mle_launcher-t PRIVATE ${PROJECT_SOURCE_DIR}/launcher/cgroup.cc)
TARGET_INCLUDE_DIRECTORIES(mle_launcher-t PRIVATE ${PROJECT_SOURCE_DIR}/launcher)
TARGET_COMPILE_DEFINITIONS(mle_worker_protocol-t PRIVATE
  MLE_LAUNCHER_EXE="$<TARGET_FILE:mle_launcher>"
  MLE_TEST_WORKER_EXE="$<TARGET_FILE:mle_test_worker>"
  )
ADD_DEPENDENCIES(mle_worker_protocol-t mle_launcher mle_test_worker)

# The GraalPy venv for the Python tests: the one built here, unless set.
SET(MLE_TEST_PYTHON_VENV "" CACHE PATH "GraalPy venv with numpy for the MLE tests (default: the built one)")
GET_PROPERTY(MLE_WORKER_JAR GLOBAL PROPERTY MLE_WORKER_JAR)
GET_PROPERTY(MLE_RESOURCE_CACHE GLOBAL PROPERTY MLE_RESOURCE_CACHE)
GET_PROPERTY(MLE_AOT_CACHE GLOBAL PROPERTY MLE_AOT_CACHE)
GET_PROPERTY(MLE_BUILT_PYTHON_VENV GLOBAL PROPERTY MLE_PYTHON_VENV)
IF(MLE_TEST_PYTHON_VENV)
  SET(MLE_TESTS_VENV ${MLE_TEST_PYTHON_VENV})
ELSE()
  SET(MLE_TESTS_VENV ${MLE_BUILT_PYTHON_VENV})
ENDIF()
FOREACH(test java_worker polyglot_worker worker_failures body_forms)
  TARGET_COMPILE_DEFINITIONS(mle_${test}-t PRIVATE
    MLE_LAUNCHER_EXE="$<TARGET_FILE:mle_launcher>"
    MLE_WORKER_EXE="$<TARGET_FILE:mle_worker>"
    MLE_WORKER_JAR="${MLE_WORKER_JAR}"
    MLE_RESOURCE_CACHE="${MLE_RESOURCE_CACHE}"
    MLE_JAVA_HOME="${MLE_JAVA_HOME}"
    MLE_TEST_PYTHON_VENV="${MLE_TESTS_VENV}"
    MLE_AOT_CACHE="${MLE_AOT_CACHE}"
    )
  ADD_DEPENDENCIES(mle_${test}-t mle_launcher mle_worker mle_worker_jar)
ENDFOREACH()

# The CPython worker's codec (exp design note 62), with the interpreter the
# worker embeds, its code and its site-packages.
IF(TARGET mle_cpython_worker)
  FIND_PACKAGE(Python3 3.12 REQUIRED COMPONENTS Interpreter Development.Embed)
  GET_PROPERTY(MLE_CPYTHON_DIR GLOBAL PROPERTY MLE_CPYTHON_DIR)
  GET_PROPERTY(MLE_PYTHON_STDLIB GLOBAL PROPERTY MLE_PYTHON_STDLIB)
  GET_PROPERTY(MLE_PYTHON_DYNLOAD GLOBAL PROPERTY MLE_PYTHON_DYNLOAD)
  SET(cpy ${PROJECT_SOURCE_DIR}/worker/cpython)
  MYSQL_ADD_EXECUTABLE(mle_cpython_codec-t cpython_codec-t.cc
    ${cpy}/codec.cc ${cpy}/module.cc ${cpy}/mailbox.cc ${PROJECT_SOURCE_DIR}/worker/common/mailbox.cc ${PROJECT_SOURCE_DIR}/worker/common/result.cc
    ADD_TEST mle_cpython_codec
    LINK_LIBRARIES mle_host Python3::Python ${MLE_GMOCK_LIB} ${MLE_GTEST_LIB} Threads::Threads
    )
  TARGET_INCLUDE_DIRECTORIES(mle_cpython_codec-t PRIVATE ${cpy} ${PROJECT_SOURCE_DIR}/worker)
  TARGET_INCLUDE_DIRECTORIES(mle_cpython_codec-t SYSTEM PRIVATE ${Python3_INCLUDE_DIRS})
  TARGET_COMPILE_DEFINITIONS(mle_cpython_codec-t PRIVATE
    MLE_PYTHON_STDLIB="${MLE_PYTHON_STDLIB}"
    MLE_PYTHON_DYNLOAD="${MLE_PYTHON_DYNLOAD}"
    MLE_CPYTHON_CODE="${cpy}/python"
    MLE_CPYTHON_SITE="${MLE_CPYTHON_DIR}/site-packages")
  ADD_DEPENDENCIES(mle_cpython_codec-t mle_cpython_layout)
ENDIF()

# The V8 worker's values (exp design note 63), in an isolate of the distribution's V8.
IF(TARGET mle_v8_worker)
  GET_PROPERTY(MLE_V8_DIR GLOBAL PROPERTY MLE_V8_DIR)
  SET(v8w ${PROJECT_SOURCE_DIR}/worker/v8)
  MYSQL_ADD_EXECUTABLE(mle_v8_values-t v8_values-t.cc ${v8w}/values.cc ${PROJECT_SOURCE_DIR}/host/tzif.cc
    ADD_TEST mle_v8_values
    LINK_LIBRARIES ${MLE_LIBNODE} ${MLE_GMOCK_LIB} ${MLE_GTEST_LIB} Threads::Threads
    )
  TARGET_INCLUDE_DIRECTORIES(mle_v8_values-t PRIVATE ${v8w} ${PROJECT_SOURCE_DIR}/worker ${PROJECT_SOURCE_DIR}/include)
  TARGET_INCLUDE_DIRECTORIES(mle_v8_values-t SYSTEM PRIVATE ${MLE_V8_INCLUDE_DIR})
ENDIF()

# The worker conformance suite (exp design note 66): every worker kind of this build, from its
# installed layout (plugin_output_directory/mle), through the real launcher.
MYSQL_ADD_EXECUTABLE(mle_worker_conformance-t worker_conformance-t.cc
  ADD_TEST mle_worker_conformance
  LINK_LIBRARIES mle_host ${MLE_GMOCK_LIB} ${MLE_GTEST_MAIN_LIB} ${MLE_GTEST_LIB} Threads::Threads
  )
TARGET_COMPILE_DEFINITIONS(mle_worker_conformance-t PRIVATE
  MLE_DIR="${CMAKE_BINARY_DIR}/plugin_output_directory/mle"
  MLE_JAVA_HOME="${MLE_JAVA_HOME}"
  MLE_LAUNCHER_EXE="$<TARGET_FILE:mle_launcher>"
  MLE_WORKER_EXE="$<TARGET_FILE:mle_worker>"
  MLE_WORKER_JAR="${MLE_WORKER_JAR}"
  MLE_RESOURCE_CACHE="${MLE_RESOURCE_CACHE}"
  MLE_TEST_PYTHON_VENV="${MLE_TESTS_VENV}"
  MLE_AOT_CACHE="${MLE_AOT_CACHE}"
  )
ADD_DEPENDENCIES(mle_worker_conformance-t mle_build_layout)
SET_TESTS_PROPERTIES(mle_worker_conformance PROPERTIES TIMEOUT 600)

# Debug builds: the component runs the scripted test worker for the language TEST
# (mle.debug_test_worker; exp design note 66, MVP review TEST-1), and MTR gets the message scripts
# from mle_proto_scripts.
TARGET_COMPILE_DEFINITIONS(component_mle PRIVATE
  $<$<CONFIG:Debug>:MLE_TEST_WORKER_EXE="$<TARGET_FILE:mle_test_worker>">)
ADD_DEPENDENCIES(component_mle mle_test_worker)
MYSQL_ADD_EXECUTABLE(mle_proto_scripts proto_scripts.cc
  LINK_LIBRARIES mle_host
  SKIP_INSTALL
  )
