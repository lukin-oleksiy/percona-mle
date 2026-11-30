# CPack project config (read by cpack for each generator): the SELinux policy package is
# for RPM-based systems only.
IF(CPACK_GENERATOR STREQUAL "DEB")
  LIST(REMOVE_ITEM CPACK_COMPONENTS_ALL MleSelinux)
ENDIF()
IF(CPACK_GENERATOR STREQUAL "RPM")
  LIST(REMOVE_ITEM CPACK_COMPONENTS_ALL MleApparmor)
  # The CPack RPM of CMake 3.31 (Oracle Linux 10's) asks "${RPM_EXECUTABLE} --suggests" whether
  # rpm knows weak dependencies but never sets RPM_EXECUTABLE: the check fails and it drops
  # every Suggests (packaging.cmake: percona-mle-tools).
  IF(NOT RPM_EXECUTABLE)
    FIND_PROGRAM(RPM_EXECUTABLE rpm)
  ENDIF()
ENDIF()
