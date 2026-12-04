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

#ifndef MLE_SHARED_TZIF_H
#define MLE_SHARED_TZIF_H

/**
  @file shared/tzif.h

  Time zones from the system's compiled zone files (TZif, RFC 8536), in
  /usr/share/zoneinfo or $TZDIR: the files glibc, zdump and the server's
  mysql_tzinfo_to_sql read. The component converts TIMESTAMP values with
  them, the V8 worker JavaScript's local time.

  Not std::chrono's tzdb: libstdc++ reads the zone data's source form
  (tzdata.zi) with a parser of its own, and it got some zones wrong: 38 of
  436 zones differed from glibc somewhere in 2000-2037 with GCC 16, 98 of
  345 with GCC 14 (America/Vancouver all summer 2026; exp note 78).

  A zone is its transitions from the file (those that change the UTC offset;
  a change of name or of DST flag alone is no transition here) and, after the
  last one, the POSIX TZ rule of the file's footer.
*/

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace mle::tz {

/** Instants [begin, end), in seconds since 1970-01-01 00:00:00 UTC, with one
    UTC offset (seconds east). begin INT64_MIN or end INT64_MAX: no change on
    that side. The neighbouring periods have other offsets. */
struct Period {
  int64_t begin = INT64_MIN;
  int64_t end = INT64_MAX;
  int32_t offset = 0;
};

/** What a local time (seconds since the epoch on the zone's clock) is:
    one instant (kUnique: in first); none (kGap: the zone skips it, first is
    the period before, second the one after); or two (kOverlap: the zone
    repeats it, first is the earlier period, second the later). */
struct LocalInfo {
  enum Kind { kUnique, kGap, kOverlap } kind = kUnique;
  Period first;
  Period second;
};

/** A POSIX TZ rule ("PST8PDT,M3.2.0,M11.1.0"), with RFC 8536's extension
    of transition times from -167 to 167 hours. */
class Rule {
 public:
  /** False for a text that is no rule. */
  bool parse(std::string_view text);
  /** The period of the rule that holds the instant. */
  Period period_at(int64_t instant) const;

 private:
  /** A transition date: Jn (1-365, 29 February never counted), n (0-365),
      or Mm.w.d (day d of week w of month m, week 5 the last). */
  struct Date {
    char kind = 'M';
    int month = 0, week = 0, weekday = 0, day = 0;
    /** Seconds after the day's midnight, local time before the change. */
    int32_t time = 7200;
  };
  /** Seconds since the epoch of the day of a date in a year. */
  static int64_t day_of(const Date &date, int64_t year);

  int32_t m_std = 0;
  bool m_dst = false;
  int32_t m_dst_offset = 0;
  Date m_start, m_end;
};

class Zone {
 public:
  /** A zone from the bytes of a TZif file; nullptr if they are no TZif file
      or count leap seconds (right/: no instants the protocol carries). */
  static std::shared_ptr<const Zone> parse(std::string_view tzif);
  /** A zone that is only a POSIX TZ rule (tests); nullptr if it is none. */
  static std::shared_ptr<const Zone> from_rule(std::string_view rule);

  /** The period that holds the instant (seconds since the epoch, UTC). */
  Period period_at(int64_t instant) const;
  int32_t offset_at(int64_t instant) const { return period_at(instant).offset; }
  /** What a local time is in this zone. */
  LocalInfo local_info(int64_t local) const;

 private:
  /** The instants at which the offset changes, ascending; m_offsets[i]
      holds before m_times[i] (and after m_times[i - 1]), the last one after
      the last time (until the rule's first change, if there is a rule). */
  std::vector<int64_t> m_times;
  std::vector<int32_t> m_offsets;
  bool m_has_rule = false;
  Rule m_rule;
};

/** The zone directory: $TZDIR if it is an absolute path, else
    /usr/share/zoneinfo. */
std::string zone_dir();

/** A zone or link of the zone directory by its name, in any letter case
    (MySQL takes europe/berlin), loaded once and kept; nullptr if there is no
    such zone. Names are relative paths of plain components ("Europe/Kiev",
    "Etc/GMT+5"): no "..", no leading '/'. Safe from any thread. */
std::shared_ptr<const Zone> find(std::string_view name);

/** The zone directory's spelling of a zone or link name given in any letter
    case ("europe/berlin" -> "Europe/Berlin"); "" if it has no such zone. */
std::string spelling(std::string_view name);

}  // namespace mle::tz

#endif  // MLE_SHARED_TZIF_H
