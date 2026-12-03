# API documentation from the code's comments, for reviewers (REVIEWING.md §7): not built by default.
#
#   ninja -C BUILD-mle mle_docs
#
# docs/cpp/html/index.html: doxygen over the C++ code and the CPython worker's Python, with REVIEWING.md as the
# main page and the specification; docs/cpp/warnings.log lists comment errors. docs/java/index.html: Javadoc of
# the JVM worker (package-private and private members too); docs/java/warnings.log lists its doclint findings.

FIND_PROGRAM(MLE_DOXYGEN doxygen)
FIND_PROGRAM(MLE_DOT dot)

SET(MLE_DOCS_DIR ${CMAKE_CURRENT_BINARY_DIR})
SET(MLE_SOURCE_DIR ${PROJECT_SOURCE_DIR})
IF(MLE_DOT)
  SET(MLE_DOCS_HAVE_DOT YES)
ELSE()
  SET(MLE_DOCS_HAVE_DOT NO)
ENDIF()

SET(docs_commands)
IF(MLE_DOXYGEN)
  CONFIGURE_FILE(Doxyfile.in ${MLE_DOCS_DIR}/Doxyfile @ONLY)
  LIST(APPEND docs_commands
    COMMAND ${CMAKE_COMMAND} -E make_directory ${MLE_DOCS_DIR}/cpp
    COMMAND ${MLE_DOXYGEN} ${MLE_DOCS_DIR}/Doxyfile)
ELSE()
  LIST(APPEND docs_commands
    COMMAND ${CMAKE_COMMAND} -E echo "mle_docs: doxygen not found, no C++ documentation")
ENDIF()

# Javadoc with the worker's dependencies (the jars Maven copied for mle-worker.jar) on the class path.
LIST(APPEND docs_commands
  COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/javadoc.sh ${MLE_JAVA_HOME}/bin/javadoc ${MLE_DOCS_DIR}/java
    ${PROJECT_SOURCE_DIR}/worker/graalvm/src/main/java ${PROJECT_BINARY_DIR}/worker/graalvm/maven/deps)

ADD_CUSTOM_TARGET(mle_docs
  ${docs_commands}
  DEPENDS mle_worker_jar
  COMMENT "API documentation in ${MLE_DOCS_DIR}"
  VERBATIM)
