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

# Percona MLE: multi-language stored programs (JavaScript, Python, Java) for
# Percona Server, run out of process (worker processes started by a
# launcher): on GraalVM, and on CPython and V8 workers. Linux only. A
# separate product, built against a configured Percona Server source tree
# (22-separate-product.md):
#
#   cmake -DMYSQL_SOURCE_DIR=<server source> -DMYSQL_BUILD_DIR=<server build> \
#         [-DMLE_JAVA_HOME=<GraalVM JDK 25>] <percona-mle>
CMAKE_MINIMUM_REQUIRED(VERSION 3.20)
PROJECT(percona-mle LANGUAGES C CXX)
LIST(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)
INCLUDE(server)
ENABLE_TESTING()

# Installed MLE directories are not writable by the group or others, whatever
# the builder's umask: workers run what is in them.
SET(CMAKE_INSTALL_DEFAULT_DIRECTORY_PERMISSIONS
  OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE
  WORLD_READ WORLD_EXECUTE)
# Which optional packages a build makes depends on the build host (Python's headers, libnode,
# selinux-policy-devel, /etc/apparmor.d): each says so in a status line. A release build sets this
# on, so that a worker that cannot be built fails it instead of leaving its package out (MVP
# review OPS-6).
OPTION(MLE_REQUIRE_ALL_WORKERS "Fail when the CPython or the V8 worker cannot be built" OFF)

# One include root for the project's own headers: paths from the source tree's root
# ("component_mle/session.h", "shared/protocol.h", "worker/v8/values.h"), and
# include/ for libmle_host's API ("mle/worker.h").
INCLUDE_DIRECTORIES(${PROJECT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/include)

ADD_SUBDIRECTORY(shared)
ADD_SUBDIRECTORY(host)
ADD_SUBDIRECTORY(launcher)
ADD_SUBDIRECTORY(worker/graalvm)
ADD_SUBDIRECTORY(worker/cpython)
ADD_SUBDIRECTORY(worker/v8)
ADD_SUBDIRECTORY(perf/harness)
ADD_SUBDIRECTORY(docs)

# The build tree gets the installed layout (include/mle/defaults.h) as
# symlinks in <build>/plugin_output_directory/mle, so component_mle finds
# its files there with the default mle.dir (<plugin dir>/mle), e.g. in MTR.
GET_PROPERTY(MLE_WORKER_JAR GLOBAL PROPERTY MLE_WORKER_JAR)
GET_PROPERTY(MLE_RESOURCE_CACHE GLOBAL PROPERTY MLE_RESOURCE_CACHE)
GET_PROPERTY(MLE_PYTHON_VENV GLOBAL PROPERTY MLE_PYTHON_VENV)
GET_PROPERTY(MLE_AOT_CACHE GLOBAL PROPERTY MLE_AOT_CACHE)
GET_FILENAME_COMPONENT(MLE_PYTHON_VENV_PARENT ${MLE_PYTHON_VENV} DIRECTORY)
SET(MLE_BUILD_LAYOUT ${CMAKE_BINARY_DIR}/plugin_output_directory/mle)
ADD_CUSTOM_TARGET(mle_build_layout ALL
  COMMAND ${CMAKE_COMMAND} -E make_directory ${MLE_BUILD_LAYOUT}
  COMMAND ${CMAKE_COMMAND} -E create_symlink
    $<TARGET_FILE:mle_launcher> ${MLE_BUILD_LAYOUT}/mle_launcher
  COMMAND ${CMAKE_COMMAND} -E create_symlink
    $<TARGET_FILE:mle_worker> ${MLE_BUILD_LAYOUT}/mle_worker
  COMMAND ${CMAKE_COMMAND} -E create_symlink
    ${MLE_WORKER_JAR} ${MLE_BUILD_LAYOUT}/mle-worker.jar
  COMMAND ${CMAKE_COMMAND} -E create_symlink
    ${MLE_RESOURCE_CACHE} ${MLE_BUILD_LAYOUT}/resources
  COMMAND ${CMAKE_COMMAND} -E create_symlink
    ${MLE_PYTHON_VENV_PARENT} ${MLE_BUILD_LAYOUT}/python-venv
  COMMAND ${CMAKE_COMMAND} -E create_symlink
    ${MLE_AOT_CACHE} ${MLE_BUILD_LAYOUT}/mle.aot
  COMMAND ${CMAKE_COMMAND} -E create_symlink
    ${CMAKE_CURRENT_SOURCE_DIR}/tools/mle_package ${MLE_BUILD_LAYOUT}/mle_package
  # The build's JDK where packages have percona-mle-jdk: the component compiles in no JDK path,
  # which on another host could name some other JDK (MVP review OPS-5).
  COMMAND ${CMAKE_COMMAND} -E create_symlink ${MLE_JAVA_HOME} ${MLE_BUILD_LAYOUT}/jdk
  COMMENT "Linking the MLE layout into plugin_output_directory/mle"
  VERBATIM
  )
ADD_DEPENDENCIES(mle_build_layout mle_launcher mle_worker mle_worker_jar)
# The CPython worker (-DMLE_CPYTHON=ON, the default with Python 3.12+; exp design note 62).
GET_PROPERTY(MLE_CPYTHON_DIR GLOBAL PROPERTY MLE_CPYTHON_DIR)
IF(MLE_CPYTHON_DIR)
  ADD_CUSTOM_COMMAND(TARGET mle_build_layout POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E create_symlink ${MLE_CPYTHON_DIR} ${MLE_BUILD_LAYOUT}/cpython
    VERBATIM)
  ADD_DEPENDENCIES(mle_build_layout mle_cpython_layout)
ENDIF()
# The V8 worker (-DMLE_V8=ON, the default with libnode's V8 headers; exp design note 63).
GET_PROPERTY(MLE_V8_DIR GLOBAL PROPERTY MLE_V8_DIR)
IF(MLE_V8_DIR)
  ADD_CUSTOM_COMMAND(TARGET mle_build_layout POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E create_symlink ${MLE_V8_DIR} ${MLE_BUILD_LAYOUT}/v8
    VERBATIM)
  ADD_DEPENDENCIES(mle_build_layout mle_v8_layout)
ENDIF()

# The DBA's tool for third-party packages (14-phase6-libraries.md §3), and
# the AOT cache maker the packages' install scripts run (21-packaging.md §3).
INSTALL(PROGRAMS tools/mle_package DESTINATION ${INSTALL_PLUGINDIR}/mle
  COMPONENT MleTools)
INSTALL(PROGRAMS tools/mle_aot_cache DESTINATION ${INSTALL_PLUGINDIR}/mle
  COMPONENT MleCore)

# The SELinux policy module (packaging/selinux; percona-mle-selinux): the
# launcher and the workers in domains of their own, mysqld_t unchanged but for
# talking to them. Needs selinux-policy-devel (RHEL and compatible).
SET(MLE_SELINUX_MAKEFILE /usr/share/selinux/devel/Makefile)
IF(EXISTS ${MLE_SELINUX_MAKEFILE})
  SET(MLE_SELINUX_DEFAULT ON)
ELSE()
  SET(MLE_SELINUX_DEFAULT OFF)
ENDIF()
OPTION(MLE_SELINUX "Build the SELinux policy module (selinux-policy-devel)"
  ${MLE_SELINUX_DEFAULT})
IF(NOT MLE_SELINUX)
  MESSAGE(STATUS "MLE SELinux policy: off (no ${MLE_SELINUX_MAKEFILE}): no percona-mle-selinux package")
ENDIF()
IF(MLE_SELINUX)
  IF(NOT EXISTS ${MLE_SELINUX_MAKEFILE})
    MESSAGE(FATAL_ERROR "MLE_SELINUX needs ${MLE_SELINUX_MAKEFILE} (selinux-policy-devel)")
  ENDIF()
  SET(se_src ${CMAKE_CURRENT_SOURCE_DIR}/packaging/selinux)
  SET(se_dir ${CMAKE_CURRENT_BINARY_DIR}/selinux)
  FILE(MAKE_DIRECTORY ${se_dir})
  ADD_CUSTOM_COMMAND(OUTPUT ${se_dir}/percona_mle.pp.bz2
    COMMAND ${CMAKE_COMMAND} -E copy ${se_src}/percona_mle.te ${se_src}/percona_mle.fc ${se_dir}
    COMMAND make -s -f ${MLE_SELINUX_MAKEFILE} percona_mle.pp 2>&1 | grep -v "duplicate definition" || true
    COMMAND bzip2 -f -9 percona_mle.pp
    WORKING_DIRECTORY ${se_dir}
    DEPENDS ${se_src}/percona_mle.te ${se_src}/percona_mle.fc
    COMMENT "Building the MLE SELinux policy module"
    )
  ADD_CUSTOM_TARGET(mle_selinux ALL DEPENDS ${se_dir}/percona_mle.pp.bz2)
  INSTALL(FILES ${se_dir}/percona_mle.pp.bz2
    DESTINATION share/selinux/packages/targeted COMPONENT MleSelinux)
ENDIF()

# The AppArmor profile (packaging/apparmor; percona-mle-apparmor, Debian and
# Ubuntu): the launcher and the workers in a profile of their own, and the
# rules mysqld's profile needs to start them. A component of its own: its
# files go to /etc whatever the prefix, so only a package installs them.
IF(EXISTS /etc/apparmor.d)
  SET(MLE_APPARMOR_DEFAULT ON)
ELSE()
  SET(MLE_APPARMOR_DEFAULT OFF)
ENDIF()
OPTION(MLE_APPARMOR "Install the AppArmor profile (/etc/apparmor.d)" ${MLE_APPARMOR_DEFAULT})
IF(NOT MLE_APPARMOR)
  MESSAGE(STATUS "MLE AppArmor profile: off (no /etc/apparmor.d): no percona-mle-apparmor package")
ENDIF()
IF(MLE_APPARMOR)
  INSTALL(FILES packaging/apparmor/percona-mle
    DESTINATION /etc/apparmor.d COMPONENT MleApparmor)
  INSTALL(FILES packaging/apparmor/percona-mle-mysqld
    DESTINATION /etc/apparmor.d/abstractions COMPONENT MleApparmor)
ENDIF()

ADD_SUBDIRECTORY(component_mle)

# The debug server (mysqld-debug, plugin_dir <plugin>/debug) gets MLE too: a
# release build installs the debug variants from a Debug build of percona-mle
# (against a debug server; MLE_DEBUG_BUILD_DIR): component_mle in
# <plugin>/debug, the debug launcher and worker in <plugin>/debug/mle, and
# there symlinks to the release runtime (jars, resources, Python, JDK, AOT
# cache), which is the same for both. The component resolves the symlinks
# (Landlock rules and the AOT cache see the real paths). Each symlink goes
# with the package of what it points to.
SET(MLE_DEBUG_BUILD_DIR "" CACHE PATH
  "A Debug build of percona-mle whose component, launcher and worker the install includes")
IF(NOT CMAKE_BUILD_TYPE_UPPER STREQUAL "DEBUG" AND MLE_DEBUG_BUILD_DIR AND
    EXISTS ${MLE_DEBUG_BUILD_DIR}/CMakeCache.txt)
  SET(MLE_DEBUG_BUILD ON)
ENDIF()
IF(MLE_DEBUG_BUILD)
  MESSAGE(STATUS "MLE: installing the debug variants from ${MLE_DEBUG_BUILD_DIR}")
  SET(MLE_DEBUG_DIR ${INSTALL_PLUGINDIR}/debug/mle)
  INSTALL_DEBUG_TARGET(component_mle
    DESTINATION ${INSTALL_PLUGINDIR}/debug COMPONENT MleCommon)
  INSTALL_DEBUG_TARGET(mle_launcher DESTINATION ${MLE_DEBUG_DIR}
    COMPONENT MleCommon)
  INSTALL_DEBUG_TARGET(mle_worker DESTINATION ${MLE_DEBUG_DIR}
    COMPONENT MleCommon)
  # resources: the JVM worker reads it (engine/, python/); packages: the default
  # mle.package_dir, which the DBA makes (mle_package): a link to nothing
  # until then, which the component takes as no packages.
  SET(MLE_DEBUG_LINKS mle-worker.jar:MleCore deps:MleCore resources:MleCommon
    mle.aot:MleCore python-venv:MlePythonRuntime packages:MleCommon)
  IF(MLE_BUILD_JDK)
    LIST(APPEND MLE_DEBUG_LINKS jdk:MleJdk)
  ENDIF()
  SET(links_dir ${CMAKE_CURRENT_BINARY_DIR}/debug-links)
  FILE(MAKE_DIRECTORY ${links_dir})
  FOREACH(entry ${MLE_DEBUG_LINKS})
    STRING(REPLACE ":" ";" entry ${entry})
    LIST(GET entry 0 name)
    LIST(GET entry 1 install_component)
    FILE(CREATE_LINK ../../mle/${name} ${links_dir}/${name} SYMBOLIC)
    INSTALL(FILES ${links_dir}/${name} DESTINATION ${MLE_DEBUG_DIR}
      COMPONENT ${install_component})
  ENDFOREACH()
ENDIF()

ADD_SUBDIRECTORY(unittest)

# Development: the server build's MTR and mysqld find the component and its
# files in the server build's plugin_output_directory, so the build links
# them there (symlinks; the server build is not otherwise changed). The
# server must be built with the language router (-DWITH_LANG_ROUTER=ON, the
# default with js_lang).
OPTION(MLE_LINK_INTO_SERVER_BUILD
  "Link component_mle and mle/ into MYSQL_BUILD_DIR/plugin_output_directory" ON)
IF(MLE_LINK_INTO_SERVER_BUILD)
  SET(server_plugins ${MYSQL_BUILD_DIR}/plugin_output_directory)
  ADD_CUSTOM_TARGET(mle_link_into_server_build ALL
    COMMAND ${CMAKE_COMMAND} -E create_symlink
      $<TARGET_FILE:component_mle> ${server_plugins}/component_mle.so
    COMMAND ${CMAKE_COMMAND} -E rm -f ${server_plugins}/mle
    COMMAND ${CMAKE_COMMAND} -E create_symlink ${MLE_BUILD_LAYOUT} ${server_plugins}/mle
    COMMENT "Linking component_mle and mle/ into ${server_plugins}"
    VERBATIM
    )
  ADD_DEPENDENCIES(mle_link_into_server_build component_mle mle_build_layout)
ENDIF()

# <build>/mtr: the server build's mysql-test-run.pl on this product's suite.
CONFIGURE_FILE(cmake/mtr.sh.in ${CMAKE_BINARY_DIR}/mtr @ONLY
  FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ
  GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)

# Packages (CPack): cmake/packaging.cmake.
INCLUDE(packaging)
