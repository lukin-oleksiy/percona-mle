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

// Shared by the component (through mle_host) and the V8 worker.

#include "shared/tzif.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <utility>

namespace mle::tz {

namespace {

constexpr int64_t kDay = 86400;

/** Days since 1970-01-01 of a proleptic Gregorian date (H. Hinnant). */
int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
  y -= m <= 2 ? 1 : 0;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const auto yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

/** The year of a day since 1970-01-01. */
int64_t year_of_day(int64_t z) {
  z += 719468;
  const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const auto doe = static_cast<unsigned>(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  const unsigned m = mp < 10 ? mp + 3 : mp - 9;
  return static_cast<int64_t>(yoe) + era * 400 + (m <= 2 ? 1 : 0);
}

bool is_leap(int64_t y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

unsigned days_in_month(int64_t y, int m) {
  static constexpr unsigned kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  return m == 2 && is_leap(y) ? 29 : kDays[m - 1];
}

int64_t floor_div(int64_t a, int64_t b) { return a / b - (a % b != 0 && (a < 0) != (b < 0) ? 1 : 0); }

/** Reads a POSIX TZ rule. */
class Reader {
 public:
  explicit Reader(std::string_view s) : m_s(s) {}
  bool done() const { return m_i >= m_s.size(); }
  char peek() const { return done() ? '\0' : m_s[m_i]; }
  bool take(char c) {
    if (peek() != c) return false;
    m_i++;
    return true;
  }
  /** A zone abbreviation: three or more letters, or <...> (RFC 8536 §3.3.1). */
  bool name() {
    if (take('<')) {
      const size_t close = m_s.find('>', m_i);
      if (close == std::string_view::npos || close - m_i < 3) return false;
      for (size_t k = m_i; k < close; k++)
        if (!std::isalnum(static_cast<unsigned char>(m_s[k])) && m_s[k] != '+' && m_s[k] != '-') return false;
      m_i = close + 1;
      return true;
    }
    size_t n = 0;
    while (std::isalpha(static_cast<unsigned char>(peek()))) m_i++, n++;
    return n >= 3;
  }
  /** [+-]h[h[h]][:mm[:ss]] in seconds, hours at most max_hours. */
  bool hms(int max_hours, int32_t *seconds) {
    const bool negative = take('-');
    if (!negative) take('+');
    int64_t parts[3] = {0, 0, 0};
    for (int part = 0; part < 3; part++) {
      if (part > 0 && !take(':')) break;
      int digits = 0;
      while (std::isdigit(static_cast<unsigned char>(peek())) && digits < 3) {
        parts[part] = parts[part] * 10 + (m_s[m_i++] - '0');
        digits++;
      }
      if (digits == 0 || (part > 0 && (digits != 2 || parts[part] > 59))) return false;
    }
    if (parts[0] > max_hours) return false;
    const int64_t total = parts[0] * 3600 + parts[1] * 60 + parts[2];
    *seconds = static_cast<int32_t>(negative ? -total : total);
    return true;
  }
  bool number(int min, int max, int *value) {
    int digits = 0, v = 0;
    while (std::isdigit(static_cast<unsigned char>(peek())) && digits < 3) v = v * 10 + (m_s[m_i++] - '0'), digits++;
    if (digits == 0 || v < min || v > max) return false;
    *value = v;
    return true;
  }

 private:
  std::string_view m_s;
  size_t m_i = 0;
};

/** The bytes of a file, at most 1 MiB (zone files have a few KB). */
std::optional<std::string> read_file(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return std::nullopt;
  std::string bytes;
  char buffer[8192];
  while (in.read(buffer, sizeof buffer) || in.gcount() > 0) {
    bytes.append(buffer, static_cast<size_t>(in.gcount()));
    if (bytes.size() > (1u << 20)) return std::nullopt;
  }
  return bytes;
}

/** A zone name that is a relative path inside the zone directory and nothing else. */
bool is_valid_name(std::string_view name) {
  if (name.empty() || name.size() > 255 || name.front() == '/' || name.back() == '/') return false;
  bool component_start = true;
  for (const char c : name) {
    if (c == '/') {
      if (component_start) return false;  // "//"
      component_start = true;
      continue;
    }
    if (component_start && c == '.') return false;  // ".", "..", hidden files
    component_start = false;
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-' && c != '+') return false;
  }
  return true;
}

bool same_ignoring_case(std::string_view a, std::string_view b) {
  return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
           return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
         });
}

std::mutex g_mutex;
/** Zones loaded, by their spelling in the zone directory. */
std::map<std::string, std::shared_ptr<const Zone>, std::less<>> g_zones;
/** The zone directory's files (relative paths), listed once for names in another letter case. */
std::vector<std::string> g_names;
bool g_listed = false;

/** The zone of exactly this name, loaded once. Under g_mutex. */
std::shared_ptr<const Zone> load(const std::string &name) {
  if (const auto it = g_zones.find(name); it != g_zones.end()) return it->second;
  const std::optional<std::string> bytes = read_file(zone_dir() + "/" + name);
  if (!bytes) return nullptr;
  std::shared_ptr<const Zone> zone = Zone::parse(*bytes);
  if (zone != nullptr) g_zones.emplace(name, zone);
  return zone;
}

/** Lists the zone directory's files once. Under g_mutex. */
void list_names() {
  if (g_listed) return;
  g_listed = true;
  namespace fs = std::filesystem;
  const fs::path dir = zone_dir();
  std::error_code ec;
  fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
  for (; !ec && it != end; it.increment(ec)) {
    const std::string file = it->path().filename().string();
    if (it.depth() == 0 && it->is_directory(ec) && (file == "posix" || file == "right" || file == "leap")) {
      it.disable_recursion_pending();  // the same zones again, or with leap seconds
      continue;
    }
    if (it->is_regular_file(ec)) g_names.push_back(it->path().lexically_relative(dir).generic_string());
  }
}

}  // namespace

// ---------------------------------------------------------------- Rule

bool Rule::parse(std::string_view text) {
  Reader r(text);
  *this = Rule();
  int32_t west = 0;
  if (!r.name() || !r.hms(24, &west)) return false;
  m_std = -west;  // POSIX offsets count hours west of Greenwich
  if (r.done()) return true;
  if (!r.name()) return false;
  m_dst = true;
  m_dst_offset = m_std + 3600;
  if (r.peek() != ',' && !r.done()) {
    if (!r.hms(24, &west)) return false;
    m_dst_offset = -west;
  }
  const auto date = [&r](Date *d) {
    if (r.take('J')) {
      d->kind = 'J';
      if (!r.number(1, 365, &d->day)) return false;
    } else if (r.take('M')) {
      d->kind = 'M';
      if (!r.number(1, 12, &d->month) || !r.take('.') || !r.number(1, 5, &d->week) || !r.take('.') ||
          !r.number(0, 6, &d->weekday))
        return false;
    } else {
      d->kind = 'n';
      if (!r.number(0, 365, &d->day)) return false;
    }
    if (r.take('/')) return r.hms(167, &d->time);
    return true;
  };
  if (r.done()) {
    // No dates: glibc's default, the United States' rules since 2007.
    m_start = {'M', 3, 2, 0, 0, 7200};
    m_end = {'M', 11, 1, 0, 0, 7200};
  } else if (!r.take(',') || !date(&m_start) || !r.take(',') || !date(&m_end) || !r.done()) {
    return false;
  }
  if (m_dst_offset == m_std) m_dst = false;
  return true;
}

int64_t Rule::day_of(const Date &date, int64_t year) {
  const int64_t jan1 = days_from_civil(year, 1, 1);
  switch (date.kind) {
    case 'J':
      return (jan1 + date.day - 1 + (is_leap(year) && date.day >= 60 ? 1 : 0)) * kDay;
    case 'n':
      return (jan1 + date.day) * kDay;
    default: {
      const int64_t first = days_from_civil(year, static_cast<unsigned>(date.month), 1);
      const int64_t weekday = ((first + 4) % 7 + 7) % 7;  // 1970-01-01 was a Thursday
      int64_t day = (date.weekday - weekday + 7) % 7 + (date.week - 1) * 7;
      while (day >= days_in_month(year, date.month)) day -= 7;  // week 5: the last
      return (first + day) * kDay;
    }
  }
}

Period Rule::period_at(int64_t instant) const {
  if (!m_dst) return {INT64_MIN, INT64_MAX, m_std};
  // Years far from any date MySQL or JavaScript has keep their arithmetic in range.
  constexpr int64_t kLimit = int64_t{1} << 50;
  const int64_t at = std::clamp(instant, -kLimit, kLimit);
  const int64_t year = year_of_day(floor_div(at + m_std, kDay));
  // The changes of five years around the instant: to DST at the start date (local standard
  // time), to standard time at the end date (local DST). Two at one instant (DST all year:
  // "EST5EDT,0/0,J365/25") leave the later one.
  std::vector<std::pair<int64_t, int32_t>> changes;
  for (int64_t y = year - 2; y <= year + 2; y++) {
    changes.emplace_back(day_of(m_start, y) + m_start.time - m_std, m_dst_offset);
    changes.emplace_back(day_of(m_end, y) + m_end.time - m_dst_offset, m_std);
  }
  std::stable_sort(changes.begin(), changes.end(),
                   [](const auto &a, const auto &b) { return a.first < b.first; });
  std::vector<std::pair<int64_t, int32_t>> unique;
  for (const auto &c : changes) {
    if (!unique.empty() && unique.back().first == c.first)
      unique.back() = c;
    else
      unique.push_back(c);
  }
  // All to one offset: that offset all the time.
  if (std::all_of(unique.begin(), unique.end(), [&](const auto &c) { return c.second == unique[0].second; }))
    return {INT64_MIN, INT64_MAX, unique[0].second};
  Period p;
  p.offset = unique[0].second == m_dst_offset ? m_std : m_dst_offset;
  for (const auto &[time, offset] : unique) {
    if (offset == p.offset) continue;
    if (time > instant) {
      p.end = time;
      break;
    }
    p.begin = time;
    p.offset = offset;
  }
  // A period of a rule that changes its offset lasts less than a year: one that reaches the
  // window's first or last change has no change on that side (DST all year, whose end and next
  // start fall together and leave those two unpaired).
  if (p.begin != INT64_MIN && p.begin <= unique.front().first) p.begin = INT64_MIN;
  if (p.end != INT64_MAX && p.end >= unique.back().first) p.end = INT64_MAX;
  return p;
}

// ---------------------------------------------------------------- Zone

std::shared_ptr<const Zone> Zone::parse(std::string_view d) {
  const auto u32 = [&d](size_t at) {
    return static_cast<uint32_t>(static_cast<unsigned char>(d[at])) << 24 |
           static_cast<uint32_t>(static_cast<unsigned char>(d[at + 1])) << 16 |
           static_cast<uint32_t>(static_cast<unsigned char>(d[at + 2])) << 8 |
           static_cast<uint32_t>(static_cast<unsigned char>(d[at + 3]));
  };
  const auto u64 = [&u32](size_t at) { return static_cast<uint64_t>(u32(at)) << 32 | u32(at + 4); };
  struct Counts {
    uint64_t isut, isstd, leap, time, type, chars;
  };
  const auto header = [&](size_t at, Counts *c) {
    if (d.size() < at + 44 || d.substr(at, 4) != "TZif") return false;
    *c = {u32(at + 20), u32(at + 24), u32(at + 28), u32(at + 32), u32(at + 36), u32(at + 40)};
    return c->type >= 1 && c->type <= 256 && c->time <= 100000 && c->leap <= 10000 && c->chars <= 10000 &&
           c->isut <= c->type && c->isstd <= c->type;
  };
  const auto block = [](const Counts &c, uint64_t time_size) {
    return c.time * time_size + c.time + c.type * 6 + c.chars + c.leap * (time_size + 4) + c.isstd + c.isut;
  };
  Counts c;
  if (!header(0, &c)) return nullptr;
  const char version = d[4];
  size_t at = 44;
  uint64_t time_size = 4;
  if (version >= '2') {
    // Version 2 and later: the version 1 block, then the same with 64-bit times.
    at = 44 + block(c, 4);
    if (!header(at, &c)) return nullptr;
    at += 44;
    time_size = 8;
  }
  if (d.size() < at + block(c, time_size)) return nullptr;
  if (c.leap > 0) return nullptr;  // leap seconds (right/): not the protocol's instants
  auto zone = std::make_shared<Zone>();
  const size_t times = at, indices = times + c.time * time_size, types = indices + c.time;
  const auto offset_of = [&](size_t type) { return static_cast<int32_t>(u32(types + type * 6)); };
  for (uint64_t t = 0; t < c.type; t++) {
    const int32_t offset = offset_of(t);
    if (offset < -89999 || offset > 93599) return nullptr;  // RFC 8536 §3.2
  }
  // Before the first transition: time type 0 (RFC 8536 §3.2).
  zone->m_offsets.push_back(offset_of(0));
  int64_t previous = INT64_MIN;
  for (uint64_t i = 0; i < c.time; i++) {
    const int64_t time = time_size == 8 ? static_cast<int64_t>(u64(times + i * 8))
                                        : static_cast<int32_t>(u32(times + i * 4));
    const auto type = static_cast<unsigned char>(d[indices + i]);
    if (type >= c.type || (i > 0 && time <= previous)) return nullptr;
    previous = time;
    const int32_t offset = offset_of(type);
    if (offset == zone->m_offsets.back()) continue;  // a change of name or DST flag only
    zone->m_times.push_back(time);
    zone->m_offsets.push_back(offset);
  }
  // The footer: "\n" POSIX TZ rule "\n", for instants after the last transition. Like glibc,
  // a rule that cannot be read is ignored (the last offset then holds).
  const size_t footer = at + block(c, time_size);
  if (version >= '2' && footer < d.size() && d[footer] == '\n') {
    const size_t close = d.find('\n', footer + 1);
    if (close != std::string_view::npos && close > footer + 1)
      zone->m_has_rule = zone->m_rule.parse(d.substr(footer + 1, close - footer - 1));
  }
  return zone;
}

std::shared_ptr<const Zone> Zone::from_rule(std::string_view rule) {
  auto zone = std::make_shared<Zone>();
  if (!zone->m_rule.parse(rule)) return nullptr;
  zone->m_has_rule = true;
  zone->m_offsets.push_back(zone->m_rule.period_at(0).offset);
  return zone;
}

Period Zone::period_at(int64_t instant) const {
  const auto next = std::upper_bound(m_times.begin(), m_times.end(), instant);
  const auto i = static_cast<size_t>(next - m_times.begin());
  if (i < m_times.size() || !m_has_rule)
    return {i > 0 ? m_times[i - 1] : INT64_MIN, i < m_times.size() ? m_times[i] : INT64_MAX, m_offsets[i]};
  // After the last transition: the rule's, from that transition on.
  Period p = m_rule.period_at(instant);
  if (!m_times.empty() && p.begin < m_times.back()) p.begin = m_times.back();
  return p;
}

LocalInfo Zone::local_info(int64_t local) const {
  // Offsets are within a day each way: the period of local - offset(local) is the one that holds
  // local, or a neighbour of it.
  Period p = period_at(local - offset_at(local));
  for (int step = 0; step < 8; step++) {
    const bool has_prev = p.begin != INT64_MIN, has_next = p.end != INT64_MAX;
    if (has_prev && local < p.begin + p.offset) {
      const Period before = period_at(p.begin - 1);
      if (local >= p.begin + before.offset) return {LocalInfo::kGap, before, p};
      p = before;
      continue;
    }
    if (has_next && local >= p.end + p.offset) {
      const Period after = period_at(p.end);
      if (local < p.end + after.offset) return {LocalInfo::kGap, p, after};
      p = after;
      continue;
    }
    // local is one of p's local times; the earlier or the later period may have it too.
    if (has_prev) {
      const Period before = period_at(p.begin - 1);
      if (local < p.begin + before.offset) return {LocalInfo::kOverlap, before, p};
    }
    if (has_next) {
      const Period after = period_at(p.end);
      if (local >= p.end + after.offset) return {LocalInfo::kOverlap, p, after};
    }
    break;
  }
  return {LocalInfo::kUnique, p, {}};
}

// ---------------------------------------------------------------- the zone directory

std::string zone_dir() {
  const char *dir = getenv("TZDIR");
  return dir != nullptr && dir[0] == '/' ? dir : "/usr/share/zoneinfo";
}

std::string spelling(std::string_view name) {
  if (!is_valid_name(name)) return "";
  std::lock_guard<std::mutex> lock(g_mutex);
  if (load(std::string(name)) != nullptr) return std::string(name);
  list_names();
  for (const std::string &file : g_names)
    if (same_ignoring_case(file, name) && load(file) != nullptr) return file;
  return "";
}

std::shared_ptr<const Zone> find(std::string_view name) {
  const std::string exact = spelling(name);
  if (exact.empty()) return nullptr;
  std::lock_guard<std::mutex> lock(g_mutex);
  return load(exact);
}

}  // namespace mle::tz
