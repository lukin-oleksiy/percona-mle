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

// The zone files' reader (include/mle/tzif.hpp) against glibc, which reads the same files: every
// zone of this system from 1900 to 2100 (its transitions, and the POSIX rule after the last one),
// POSIX rules on their own, local times in gaps and overlaps, and zone names (exp note 78).

#include <gtest/gtest.h>

#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "mle/tzif.hpp"

namespace mle_tzif_unittest {

using mle::tz::LocalInfo;
using mle::tz::Period;
using mle::tz::Zone;

constexpr int64_t kDay = 86400;
constexpr int64_t k1900 = -2208988800;  // 1900-01-01 00:00:00 UTC
constexpr int64_t k2100 = 4102444800;   // 2100-01-01 00:00:00 UTC

/** glibc's local time under TZ for the life of a test. */
class Glibc {
 public:
  explicit Glibc(const std::string &tz) {
    if (const char *old = getenv("TZ"); old != nullptr) m_saved = old, m_had = true;
    setenv("TZ", tz.c_str(), 1);
    tzset();
  }
  ~Glibc() {
    if (m_had)
      setenv("TZ", m_saved.c_str(), 1);
    else
      unsetenv("TZ");
    tzset();
  }
  static int64_t offset(int64_t t) {
    const time_t at = static_cast<time_t>(t);
    struct tm tm {};
    localtime_r(&at, &tm);
    return tm.tm_gmtoff;
  }

 private:
  std::string m_saved;
  bool m_had = false;
};

/** Differences between a zone and glibc under TZ: at every period's ends and every week inside. */
int differences(const Zone &zone, std::string *first, int64_t from = k1900) {
  int count = 0;
  const auto check = [&](int64_t t, int64_t mine) {
    if (mine == Glibc::offset(t)) return;
    if (count++ == 0)
      *first = "at " + std::to_string(t) + ": " + std::to_string(mine) + ", glibc " +
               std::to_string(Glibc::offset(t));
  };
  for (int64_t t = from; t < k2100;) {
    const Period p = zone.period_at(t);
    EXPECT_LE(p.begin, t);
    EXPECT_GT(p.end, t);
    check(t, p.offset);
    const int64_t end = std::min(p.end, k2100);
    for (int64_t s = t + 7 * kDay; s < end; s += 7 * kDay) check(s, p.offset);
    check(end - 1, p.offset);
    if (p.end >= k2100) break;
    const Period next = zone.period_at(p.end);
    EXPECT_NE(next.offset, p.offset) << "neighbours with one offset at " << p.end;
    EXPECT_EQ(next.begin, p.end);
    t = p.end;
  }
  return count;
}

std::vector<std::string> zone_names() {
  namespace fs = std::filesystem;
  std::vector<std::string> names;
  const fs::path dir = mle::tz::zone_dir();
  std::error_code ec;
  for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    const std::string file = it->path().filename().string();
    if (it.depth() == 0 && it->is_directory() && (file == "posix" || file == "right" || file == "leap")) {
      it.disable_recursion_pending();
      continue;
    }
    if (!it->is_regular_file()) continue;
    std::ifstream in(it->path(), std::ios::binary);
    char magic[4] = {};
    if (in.read(magic, 4) && std::string(magic, 4) == "TZif")
      names.push_back(it->path().lexically_relative(dir).generic_string());
  }
  return names;
}

TEST(MleTzif, EveryZoneAgreesWithGlibc) {
  const std::vector<std::string> names = zone_names();
  ASSERT_GT(names.size(), 300u) << "no zone files in " << mle::tz::zone_dir();
  int failed = 0;
  for (const std::string &name : names) {
    const auto zone = mle::tz::find(name);
    ASSERT_NE(zone, nullptr) << name;
    Glibc tz(":" + name);
    std::string first;
    const int n = differences(*zone, &first);
    if (n > 0 && failed++ < 20) ADD_FAILURE() << name << ": " << n << " differences, first " << first;
  }
  EXPECT_EQ(failed, 0) << "of " << names.size() << " zones";
}

TEST(MleTzif, RulesAgreeWithGlibc) {
  // Northern and southern summer time; negative and over-24-hour transition times; half-hour
  // and 45-minute offsets; Julian days with and without 29 February; no DST.
  for (const char *rule : {"EST5EDT,M3.2.0,M11.1.0", "AEST-10AEDT,M10.1.0,M4.1.0/3",
                           "<-03>3<-02>,M3.5.0/-2,M10.5.0/-1", "IST-2IDT,M3.4.4/26,M10.5.0",
                           "<+1030>-10:30<+11>-11,M10.1.0,M4.1.0", "CET-1CEST,M3.5.0,M10.5.0/3",
                           "XXX3YYY,J60/2,J300", "XXX3YYY,59/2,300",
                           "<+0545>-5:45", "GMT0", "NZST-12NZDT,M9.5.0,M4.1.0/3"}) {
    SCOPED_TRACE(rule);
    const auto zone = Zone::from_rule(rule);
    ASSERT_NE(zone, nullptr);
    Glibc tz(rule);
    std::string first;
    // From 1970: glibc takes a bare POSIX rule's dates in earlier years from 1970's calendar.
    EXPECT_EQ(differences(*zone, &first, 0), 0) << first;
  }
  // DST all year (how zic writes permanent DST, RFC 8536 §3.3.1): glibc takes a rule's dates by
  // the UTC year and shows standard time in the hours between UTC midnight and the restart.
  const auto all_year = Zone::from_rule("EST5EDT,0/0,J365/25");
  ASSERT_NE(all_year, nullptr);
  for (int64_t t = 0; t < k2100; t += 3 * 3600 + 7) ASSERT_EQ(all_year->offset_at(t), -4 * 3600) << t;
  EXPECT_EQ(all_year->period_at(0).begin, INT64_MIN);
  EXPECT_EQ(all_year->period_at(0).end, INT64_MAX);
  // DST without dates (never in a zone file): the United States' rules, as glibc without a
  // posixrules file.
  const auto no_dates = Zone::from_rule("XST5XDT");
  ASSERT_NE(no_dates, nullptr);
  EXPECT_EQ(no_dates->offset_at(1782907200), -4 * 3600);  // 2026-07-01 12:00 UTC
  EXPECT_EQ(no_dates->offset_at(1768478400), -5 * 3600);  // 2026-01-15 12:00 UTC
  EXPECT_EQ(no_dates->period_at(1782907200).begin, 1772953200);  // 2026-03-08 07:00 UTC
  for (const char *bad : {"", "EST", "E5", "EST5EDT,M13.1.0,M11.1.0", "EST5EDT,M3.2.0", "EST5EDT,M3.2.0,M11.1.0x",
                          "EST25", "<+1>-1"})
    EXPECT_EQ(Zone::from_rule(bad), nullptr) << bad;
}

/** Seconds since the epoch of a UTC or local date-time. */
int64_t at(int y, unsigned mo, unsigned d, unsigned h, unsigned mi = 0) {
  struct tm tm {};
  tm.tm_year = y - 1900;
  tm.tm_mon = static_cast<int>(mo) - 1;
  tm.tm_mday = static_cast<int>(d);
  tm.tm_hour = static_cast<int>(h);
  tm.tm_min = static_cast<int>(mi);
  return timegm(&tm);
}

TEST(MleTzif, LocalTimesInGapsAndOverlaps) {
  const auto vilnius = mle::tz::find("Europe/Vilnius");
  ASSERT_NE(vilnius, nullptr);
  // 31 March 2024: 03:00-03:59 skipped (+2 -> +3 at 01:00 UTC).
  LocalInfo i = vilnius->local_info(at(2024, 3, 31, 3, 30));
  EXPECT_EQ(i.kind, LocalInfo::kGap);
  EXPECT_EQ(i.first.offset, 7200);
  EXPECT_EQ(i.second.offset, 10800);
  EXPECT_EQ(i.second.begin, at(2024, 3, 31, 1));
  // 27 October 2024: 03:00-03:59 repeated (+3 -> +2 at 01:00 UTC).
  i = vilnius->local_info(at(2024, 10, 27, 3, 30));
  EXPECT_EQ(i.kind, LocalInfo::kOverlap);
  EXPECT_EQ(i.first.offset, 10800);
  EXPECT_EQ(i.second.offset, 7200);
  i = vilnius->local_info(at(2024, 10, 27, 4, 0));
  EXPECT_EQ(i.kind, LocalInfo::kUnique);
  EXPECT_EQ(i.first.offset, 7200);
  i = vilnius->local_info(at(2024, 6, 1, 12));
  EXPECT_EQ(i.kind, LocalInfo::kUnique);
  EXPECT_EQ(i.first.offset, 10800);
  EXPECT_EQ(i.first.begin, at(2024, 3, 31, 1));
  EXPECT_EQ(i.first.end, at(2024, 10, 27, 1));
  // Apia skipped the whole of 30 December 2011 (-10 -> +14).
  const auto apia = mle::tz::find("Pacific/Apia");
  ASSERT_NE(apia, nullptr);
  i = apia->local_info(at(2011, 12, 30, 12));
  EXPECT_EQ(i.kind, LocalInfo::kGap);
  EXPECT_EQ(i.second.begin, at(2011, 12, 30, 10));
}

TEST(MleTzif, Names) {
  EXPECT_EQ(mle::tz::spelling("Europe/Berlin"), "Europe/Berlin");
  EXPECT_EQ(mle::tz::spelling("europe/BERLIN"), "Europe/Berlin");
  EXPECT_EQ(mle::tz::spelling("etc/gmt+5"), "Etc/GMT+5");
  EXPECT_EQ(mle::tz::spelling("Nowhere/Atlantis"), "");
  EXPECT_EQ(mle::tz::find("Nowhere/Atlantis"), nullptr);
  // Only names inside the zone directory, and only zone files.
  for (const char *name : {"", "/etc/passwd", "../../../etc/passwd", "Europe/../Europe/Berlin", "./UTC", "Europe//Berlin",
                           "Europe/Berlin/", "zone.tab", "tzdata.zi"})
    EXPECT_EQ(mle::tz::find(name), nullptr) << name;
  // Zones that count leap seconds have no instants the protocol carries.
  if (std::filesystem::exists(mle::tz::zone_dir() + "/right/UTC")) EXPECT_EQ(mle::tz::find("right/UTC"), nullptr);
  // One zone, loaded once.
  EXPECT_EQ(mle::tz::find("Europe/Berlin"), mle::tz::find("europe/berlin"));
}

TEST(MleTzif, DamagedFiles) {
  std::ifstream in(mle::tz::zone_dir() + "/Europe/Berlin", std::ios::binary);
  const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  ASSERT_GT(bytes.size(), 100u);
  ASSERT_NE(Zone::parse(bytes), nullptr);
  for (size_t cut : {size_t{0}, size_t{4}, size_t{43}, size_t{44}, size_t{60}, bytes.size() / 2})
    EXPECT_EQ(Zone::parse(bytes.substr(0, cut)), nullptr) << cut;
  std::string wrong = bytes;
  wrong[0] = 'X';
  EXPECT_EQ(Zone::parse(wrong), nullptr);
}

}  // namespace mle_tzif_unittest
