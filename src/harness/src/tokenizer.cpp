#include <harness/tokenizer.h>

#include <cstdint>
#include <fstream>
#include <limits>
#include <queue>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "unicode_cats.inc"

namespace Harness {
namespace {

int b64_val(unsigned char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

std::string b64_decode(std::string_view s) {
  std::string out;
  out.reserve(s.size() * 3 / 4);
  int val = 0;
  int valb = -8;
  for (unsigned char c : s) {
    if (c == '=') break;
    const int d = b64_val(c);
    if (d < 0) continue;
    val = (val << 6) + d;
    valb += 6;
    if (valb >= 0) {
      out.push_back(static_cast<char>((val >> valb) & 0xFF));
      valb -= 8;
    }
  }
  return out;
}

using RankMap = std::unordered_map<std::string, int>;

RankMap load_ranks() {
  RankMap ranks;
  ranks.reserve(100256);
  std::ifstream in(CL100K_RANKS_PATH);
  if (!in) return ranks;
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty()) continue;
    const auto space = line.find(' ');
    if (space == std::string::npos) continue;
    std::string token = b64_decode(std::string_view(line).substr(0, space));
    const int rank = std::stoi(line.substr(space + 1));
    ranks.emplace(std::move(token), rank);
  }
  return ranks;
}

const RankMap& ranks() {
  static const RankMap loaded = load_ranks();
  return loaded;
}

struct Cp {
  char32_t cp = 0;
  std::size_t byte_off = 0;
  std::size_t byte_len = 0;
};

bool next_cp(std::string_view s, std::size_t& i, char32_t& cp, std::size_t& len) {
  if (i >= s.size()) return false;
  const auto u = [](char c) { return static_cast<unsigned char>(c); };
  const unsigned char b0 = u(s[i]);
  auto invalid = [&] {
    cp = b0;
    len = 1;
    ++i;
    return true;
  };
  if (b0 < 0x80) {
    cp = b0;
    len = 1;
    ++i;
    return true;
  }
  if ((b0 & 0xE0) == 0xC0 && i + 1 < s.size() && (u(s[i + 1]) & 0xC0) == 0x80) {
    cp = (static_cast<char32_t>(b0 & 0x1F) << 6) | (u(s[i + 1]) & 0x3F);
    if (cp < 0x80) return invalid();
    len = 2;
    i += 2;
    return true;
  }
  if ((b0 & 0xF0) == 0xE0 && i + 2 < s.size() && (u(s[i + 1]) & 0xC0) == 0x80 &&
      (u(s[i + 2]) & 0xC0) == 0x80) {
    cp = (static_cast<char32_t>(b0 & 0x0F) << 12) | (static_cast<char32_t>(u(s[i + 1]) & 0x3F) << 6) |
         (u(s[i + 2]) & 0x3F);
    if (cp < 0x800) return invalid();
    len = 3;
    i += 3;
    return true;
  }
  if ((b0 & 0xF8) == 0xF0 && i + 3 < s.size() && (u(s[i + 1]) & 0xC0) == 0x80 &&
      (u(s[i + 2]) & 0xC0) == 0x80 && (u(s[i + 3]) & 0xC0) == 0x80) {
    cp = (static_cast<char32_t>(b0 & 0x07) << 18) | (static_cast<char32_t>(u(s[i + 1]) & 0x3F) << 12) |
         (static_cast<char32_t>(u(s[i + 2]) & 0x3F) << 6) | (u(s[i + 3]) & 0x3F);
    if (cp < 0x10000 || cp > 0x10FFFF) return invalid();
    len = 4;
    i += 4;
    return true;
  }
  return invalid();
}

std::vector<Cp> codepoints(std::string_view s) {
  std::vector<Cp> out;
  std::size_t i = 0;
  while (i < s.size()) {
    Cp c;
    c.byte_off = i;
    if (!next_cp(s, i, c.cp, c.byte_len)) break;
    out.push_back(c);
  }
  return out;
}

std::string_view slice_bytes(std::string_view raw, const std::vector<Cp>& chars, std::size_t a,
                             std::size_t b) {
  const std::size_t start = chars[a].byte_off;
  const std::size_t end = chars[b - 1].byte_off + chars[b - 1].byte_len;
  return raw.substr(start, end - start);
}

char ascii_lower(char32_t c) {
  if (c >= 'A' && c <= 'Z') return static_cast<char>(c - 'A' + 'a');
  if (c >= 'a' && c <= 'z') return static_cast<char>(c);
  return 0;
}

bool is_newline(char32_t c) { return c == '\n' || c == '\r'; }

std::int64_t bpe_count(std::string_view piece) {
  const RankMap& map = ranks();
  if (piece.empty()) return 0;
  if (map.contains(std::string(piece))) return 1;
  if (piece.size() == 1) return 1;

  struct Tok {
    int prev = -1;
    int next = -1;
    std::size_t start = 0;
    std::size_t length = 0;
  };
  const int n = static_cast<int>(piece.size());
  std::vector<Tok> toks(static_cast<std::size_t>(n));
  for (int i = 0; i < n; ++i) {
    toks[static_cast<std::size_t>(i)].start = static_cast<std::size_t>(i);
    toks[static_cast<std::size_t>(i)].length = 1;
    toks[static_cast<std::size_t>(i)].prev = i - 1;
    toks[static_cast<std::size_t>(i)].next = i + 1 < n ? i + 1 : -1;
  }

  auto pair_rank = [&](int i) -> int {
    if (i < 0) return std::numeric_limits<int>::max();
    const Tok& a = toks[static_cast<std::size_t>(i)];
    if (a.next < 0) return std::numeric_limits<int>::max();
    const Tok& b = toks[static_cast<std::size_t>(a.next)];
    std::string key;
    key.append(piece.data() + a.start, a.length);
    key.append(piece.data() + b.start, b.length);
    const auto it = map.find(key);
    return it == map.end() ? std::numeric_limits<int>::max() : it->second;
  };

  struct Item {
    int rank = 0;
    int i = 0;
    std::size_t len_i = 0;
    std::size_t len_j = 0;
    bool operator>(const Item& other) const {
      if (rank != other.rank) return rank > other.rank;
      return i > other.i;
    }
  };
  std::priority_queue<Item, std::vector<Item>, std::greater<Item>> heap;
  auto push_pair = [&](int i) {
    const int rank = pair_rank(i);
    if (rank == std::numeric_limits<int>::max()) return;
    const Tok& a = toks[static_cast<std::size_t>(i)];
    const Tok& b = toks[static_cast<std::size_t>(a.next)];
    heap.push({rank, i, a.length, b.length});
  };
  for (int i = 0; i < n - 1; ++i) push_pair(i);

  int count = n;
  while (!heap.empty()) {
    const Item item = heap.top();
    heap.pop();
    Tok& a = toks[static_cast<std::size_t>(item.i)];
    if (a.length == 0 || a.length != item.len_i || a.next < 0) continue;
    Tok& b = toks[static_cast<std::size_t>(a.next)];
    if (b.length == 0 || b.length != item.len_j) continue;
    a.length += b.length;
    b.length = 0;
    const int k = b.next;
    a.next = k;
    if (k >= 0) toks[static_cast<std::size_t>(k)].prev = item.i;
    --count;
    push_pair(a.prev);
    push_pair(item.i);
  }
  return count;
}

std::vector<std::string_view> split_cl100k(std::string_view text, const std::vector<Cp>& chars) {
  std::vector<std::string_view> pieces;
  const std::size_t n = chars.size();
  std::size_t idx = 0;
  while (idx < n) {
    const char32_t c = chars[idx].cp;

    if (c == '\'' && idx + 1 < n) {
      const char n1 = ascii_lower(chars[idx + 1].cp);
      if (n1 == 's' || n1 == 'd' || n1 == 'm' || n1 == 't') {
        pieces.push_back(slice_bytes(text, chars, idx, idx + 2));
        idx += 2;
        continue;
      }
      if ((n1 == 'l' || n1 == 'v' || n1 == 'r') && idx + 2 < n) {
        const char n2 = ascii_lower(chars[idx + 2].cp);
        if ((n1 == 'l' && n2 == 'l') || (n1 == 'v' && n2 == 'e') || (n1 == 'r' && n2 == 'e')) {
          pieces.push_back(slice_bytes(text, chars, idx, idx + 3));
          idx += 3;
          continue;
        }
      }
    }

    if (!is_newline(c) && !is_letter_cp(c) && !is_number_cp(c) && idx + 1 < n &&
        is_letter_cp(chars[idx + 1].cp)) {
      std::size_t j = idx + 1;
      while (j < n && is_letter_cp(chars[j].cp)) ++j;
      pieces.push_back(slice_bytes(text, chars, idx, j));
      idx = j;
      continue;
    }
    if (is_letter_cp(c)) {
      std::size_t j = idx;
      while (j < n && is_letter_cp(chars[j].cp)) ++j;
      pieces.push_back(slice_bytes(text, chars, idx, j));
      idx = j;
      continue;
    }

    if (is_number_cp(c)) {
      std::size_t j = idx;
      while (j < n && is_number_cp(chars[j].cp) && (j - idx) < 3) ++j;
      pieces.push_back(slice_bytes(text, chars, idx, j));
      idx = j;
      continue;
    }

    if (c == ' ' && idx + 1 < n) {
      const char32_t c2 = chars[idx + 1].cp;
      if (!is_space_cp(c2) && !is_letter_cp(c2) && !is_number_cp(c2)) {
        std::size_t j = idx + 1;
        while (j < n) {
          const char32_t cj = chars[j].cp;
          if (is_space_cp(cj) || is_letter_cp(cj) || is_number_cp(cj)) break;
          ++j;
        }
        while (j < n && is_newline(chars[j].cp)) ++j;
        pieces.push_back(slice_bytes(text, chars, idx, j));
        idx = j;
        continue;
      }
    }
    if (!is_space_cp(c) && !is_letter_cp(c) && !is_number_cp(c)) {
      std::size_t j = idx;
      while (j < n) {
        const char32_t cj = chars[j].cp;
        if (is_space_cp(cj) || is_letter_cp(cj) || is_number_cp(cj)) break;
        ++j;
      }
      while (j < n && is_newline(chars[j].cp)) ++j;
      pieces.push_back(slice_bytes(text, chars, idx, j));
      idx = j;
      continue;
    }

    std::size_t j = idx;
    while (j < n && is_space_cp(chars[j].cp) && !is_newline(chars[j].cp)) ++j;
    if (j < n && is_newline(chars[j].cp)) {
      pieces.push_back(slice_bytes(text, chars, idx, j + 1));
      idx = j + 1;
      continue;
    }

    if (is_space_cp(c)) {
      j = idx;
      while (j < n && is_space_cp(chars[j].cp)) ++j;
      pieces.push_back(slice_bytes(text, chars, idx, j));
      idx = j;
      continue;
    }

    pieces.push_back(slice_bytes(text, chars, idx, idx + 1));
    ++idx;
  }
  return pieces;
}

}  // namespace

std::int64_t count_tokens(std::string_view text) {
  if (text.empty()) return 0;
  const std::vector<Cp> chars = codepoints(text);
  std::int64_t n = 0;
  for (std::string_view piece : split_cl100k(text, chars)) n += bpe_count(piece);
  return n;
}

}  // namespace Harness
