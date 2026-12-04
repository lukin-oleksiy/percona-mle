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

# libmle_shared: what every MLE process uses (the component through libmle_host,
# the launcher, the native workers): the wire protocol's constants and layouts
# (protocol.h, header only), the launcher's control messages and the reader of
# the system's zone files. No MySQL dependency.
ADD_LIBRARY(mle_shared STATIC
  launcher_protocol.cc
  tzif.cc
  )
SET_TARGET_PROPERTIES(mle_shared PROPERTIES POSITION_INDEPENDENT_CODE ON)
