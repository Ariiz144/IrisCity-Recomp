// gtav - flatten XenosRecomp's forward-only `while (true) { switch (pc) { ... } break; }` state
// machines into straight-line `if (pc == K)` blocks (merging non-branching runs).
//
// XenosRecomp lowers conditional jumps inside Xbox 360 shaders as `pc = N; continue;` inside a
// `while (true) { switch (pc) { ... } break; }` loop even when every jump strictly goes forward.
// DXC compiles that pattern into SPIR-V `OpLoopMerge` + a large `OpSwitch` (up to 92 cases in
// GTA V's CSM shadow lighting shader `ps_311BC83470B3F7A2`) wrapping `OpImageSampleImplicitLod`
// and `OpKill`, which balloons Intel ANV compile times and stresses Gen12's divergent loop/sampler
// scheduling (SAMPLER_INSTDONE / ROW_INSTDONE hangs on Tiger Lake Iris Xe).
//
// Shared by the runtime background shader compiler (shader_compiler.cpp) so newly streamed
// shaders get the exact same loop-free SPIR-V as the recompiled cache.

#pragma once

#include <charconv>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace gtav::native {

namespace loop_flatten_detail {

inline bool IsIdentChar(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

inline std::string_view Trim(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  return s;
}

inline bool StartsWith(std::string_view s, std::string_view prefix) {
  return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

inline void SkipWs(std::string_view s, size_t& pos) {
  while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) ++pos;
}

inline bool ParseUint32(std::string_view s, uint32_t& out) {
  if (s.empty() || !std::isdigit(static_cast<unsigned char>(s.front()))) return false;
  uint32_t val = 0;
  const auto res = std::from_chars(s.data(), s.data() + s.size(), val);
  if (res.ec != std::errc{} || res.ptr != s.data() + s.size() || val == 0xFFFFFFFFu) return false;
  out = val;
  return true;
}

inline bool MatchCaseLabel(std::string_view tr, uint32_t& out_id) {
  if (!StartsWith(tr, "case") || tr.size() < 7 || !std::isspace(static_cast<unsigned char>(tr[4]))) return false;
  if (tr.back() != ':') return false;
  return ParseUint32(Trim(tr.substr(4, tr.size() - 5)), out_id);
}

inline bool MatchPcAssign(std::string_view tr, uint32_t& out_tgt) {
  if (!StartsWith(tr, "pc") || tr.back() != ';') return false;
  size_t pos = 2;
  SkipWs(tr, pos);
  if (pos >= tr.size() || tr[pos] != '=') return false;
  ++pos;
  SkipWs(tr, pos);
  return ParseUint32(Trim(tr.substr(pos, tr.size() - 1 - pos)), out_tgt);
}

inline bool ContainsKeyword(std::string_view line, std::string_view kw) {
  size_t pos = 0;
  while ((pos = line.find(kw, pos)) != std::string_view::npos) {
    const bool left_ok = (pos == 0) || !IsIdentChar(line[pos - 1]);
    const bool right_ok = (pos + kw.size() >= line.size()) || !IsIdentChar(line[pos + kw.size()]);
    if (left_ok && right_ok) return true;
    pos += kw.size();
  }
  return false;
}

inline void UpdateBraceDepth(std::string_view line, int& depth) {
  for (char c : line) {
    if (c == '{') ++depth;
    else if (c == '}') --depth;
  }
}

struct CaseBlock {
  uint32_t id = 0;
  std::vector<std::string_view> lines;
  bool has_branch_or_break = false;
};

}  // namespace loop_flatten_detail

// Flattens a single forward-only `while (true) { switch (pc) { ... } break; }` block in `text`.
// Returns true if `text` was rewritten; leaves `text` untouched if the shader has any backward
// jump (real loop) or unexpected syntax.
inline bool FlattenForwardSwitchLoop(std::string& text) {
  using namespace loop_flatten_detail;

  const size_t while_pos = text.find("while (true)");
  if (while_pos == std::string::npos) return false;
  // Require a single state-machine loop.
  if (text.find("while (true)", while_pos + 12) != std::string::npos) return false;

  const std::string_view sv(text);
  size_t pos = while_pos + 12;
  SkipWs(sv, pos);
  if (pos >= sv.size() || sv[pos] != '{') return false;
  ++pos;
  SkipWs(sv, pos);
  if (!StartsWith(sv.substr(pos), "switch (pc)")) return false;
  pos += 11;
  SkipWs(sv, pos);
  if (pos >= sv.size() || sv[pos] != '{') return false;
  const size_t sw_open = pos;

  int depth = 0;
  size_t sw_close = std::string_view::npos;
  for (size_t i = sw_open; i < sv.size(); ++i) {
    if (sv[i] == '{') ++depth;
    else if (sv[i] == '}') {
      if (--depth == 0) {
        sw_close = i;
        break;
      }
    }
  }
  if (sw_close == std::string_view::npos) return false;

  size_t tail = sw_close + 1;
  SkipWs(sv, tail);
  if (!StartsWith(sv.substr(tail), "break;")) return false;
  tail += 6;
  SkipWs(sv, tail);
  if (tail >= sv.size() || sv[tail] != '}') return false;
  const size_t block_end = tail + 1;

  const std::string_view sw_body = sv.substr(sw_open + 1, sw_close - sw_open - 1);

  // Split switch body into case blocks and validate strict forward-only control flow.
  std::vector<CaseBlock> cases;
  std::unordered_set<uint32_t> jump_targets;
  int brace_depth = 0;
  bool awaiting_continue = false;
  bool seen_continue_after_pc = false;

  size_t line_start = 0;
  while (line_start < sw_body.size()) {
    size_t line_end = sw_body.find('\n', line_start);
    if (line_end == std::string_view::npos) line_end = sw_body.size();
    std::string_view raw_line = sw_body.substr(line_start, line_end - line_start);
    if (!raw_line.empty() && raw_line.back() == '\r') raw_line.remove_suffix(1);
    line_start = (line_end < sw_body.size()) ? line_end + 1 : line_end;

    const std::string_view tr = Trim(raw_line);
    if (tr.empty() || StartsWith(tr, "//")) continue;

    // A statement inside a case after `pc = T; continue;` would need a flag guard; bail cleanly.
    uint32_t cid = 0;
    const bool is_case = (brace_depth == 0 && MatchCaseLabel(tr, cid));
    const bool is_else = (tr == "else" || StartsWith(tr, "else ") || StartsWith(tr, "else{"));
    if (seen_continue_after_pc && tr != "}" && !is_case) {
      // Only permit closing braces for the `if (...) { pc = T; continue; }` chain; bail on any
      // `else` or trailing statement that could execute after dropping `continue;`.
      return false;
    }

    if (is_case) {
      if (!cases.empty() && cid <= cases.back().id) return false;
      CaseBlock cb;
      cb.id = cid;
      cases.push_back(std::move(cb));
      awaiting_continue = false;
      seen_continue_after_pc = false;
      continue;
    }

    if (cases.empty()) return false;
    CaseBlock& cur = cases.back();

    // Reject nested loops inside a case (their `continue;`/`break;` cannot be flattened).
    if (ContainsKeyword(tr, "for") || ContainsKeyword(tr, "while") || ContainsKeyword(tr, "do")) return false;
    if (is_else && seen_continue_after_pc) return false;

    // Reject nested breaks/continues that aren't the exact `pc = T; continue;` or top-level `break;`.
    if (tr == "continue;") {
      if (!awaiting_continue) return false;
      awaiting_continue = false;
      seen_continue_after_pc = true;
      continue;  // dropped: exiting the `if (pc == K)` block continues to the target guard
    }
    if (awaiting_continue) return false;  // `pc = T;` must be immediately followed by `continue;`

    if (tr == "break;") {
      if (brace_depth != 0) return false;
      cur.lines.push_back(raw_line);
      cur.has_branch_or_break = true;
      continue;
    }

    uint32_t tgt = 0;
    if (MatchPcAssign(tr, tgt)) {
      if (tgt <= cur.id) return false;  // real backward/self loop: keep while (true)
      jump_targets.insert(tgt);
      awaiting_continue = true;
      cur.has_branch_or_break = true;
      cur.lines.push_back(raw_line);
      continue;
    }

    if (ContainsKeyword(tr, "pc")) return false;
    cur.lines.push_back(raw_line);
    UpdateBraceDepth(tr, brace_depth);
    if (brace_depth < 0) return false;
  }

  if (cases.empty() || brace_depth != 0 || awaiting_continue) return false;
  if (cases.front().id != 0) return false;

  // Group consecutive straight-line cases into runs so DXC sees only real branch/target blocks.
  struct Run {
    uint32_t entry_id = 0;
    uint32_t fallthrough_id = 0xFFFFFFFFu;
    std::vector<std::string_view> lines;
    bool has_branch_or_break = false;
  };
  std::vector<Run> runs;
  for (size_t i = 0; i < cases.size(); ++i) {
    const CaseBlock& c = cases[i];
    const bool must_split = runs.empty() || jump_targets.count(c.id) || runs.back().has_branch_or_break;
    if (must_split) {
      if (!runs.empty()) runs.back().fallthrough_id = c.id;
      Run r;
      r.entry_id = c.id;
      runs.push_back(std::move(r));
    }
    Run& cur_run = runs.back();
    for (std::string_view l : c.lines) cur_run.lines.push_back(l);
    cur_run.has_branch_or_break |= c.has_branch_or_break;
  }

  std::string replacement;
  replacement.reserve(sw_body.size() + runs.size() * 48);
  replacement += "// Flattened forward-only XenosRecomp switch DAG (loop-free for Intel Gen12)\n";
  for (size_t i = 0; i < runs.size(); ++i) {
    const Run& r = runs[i];
    const bool need_guard = (i > 0);
    if (need_guard) {
      replacement += "\tif (pc == " + std::to_string(r.entry_id) + ")\n\t{\n";
    }
    if (i + 1 < runs.size()) {
      replacement += (need_guard ? "\t\t" : "\t");
      replacement += "pc = " + std::to_string(r.fallthrough_id) + ";\n";
    }
    for (std::string_view l : r.lines) {
      if (need_guard) replacement += '\t';
      if (Trim(l) == "break;") {
        replacement.append(l.substr(0, l.find('b')));
        replacement += "pc = 0xFFFFFFFFu;";
      } else {
        replacement.append(l);
      }
      replacement += '\n';
    }
    if (need_guard) {
      replacement += "\t}\n";
    }
  }

  std::string out;
  out.reserve(text.size() + replacement.size());
  out.append(text.data(), while_pos);
  out.append(replacement);
  out.append(text.data() + block_end, text.size() - block_end);
  text = std::move(out);
  return true;
}

}  // namespace gtav::native
