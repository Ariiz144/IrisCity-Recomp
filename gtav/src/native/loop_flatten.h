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

#include <cctype>
#include <cstdint>
#include <regex>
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

inline bool ContainsStandalonePc(std::string_view line) {
  size_t pos = 0;
  while ((pos = line.find("pc", pos)) != std::string_view::npos) {
    const bool left_ok = (pos == 0) || !IsIdentChar(line[pos - 1]);
    const bool right_ok = (pos + 2 >= line.size()) || !IsIdentChar(line[pos + 2]);
    if (left_ok && right_ok) return true;
    pos += 2;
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
  std::vector<std::string> lines;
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

  static const std::regex kHdr(R"(^while \(true\)\s*\{\s*switch \(pc\)\s*\{)");
  std::smatch m_hdr;
  const std::string tail_from_while = text.substr(while_pos);
  if (!std::regex_search(tail_from_while, m_hdr, kHdr)) return false;

  const size_t sw_open_rel = tail_from_while.find('{', tail_from_while.find("switch"));
  int depth = 0;
  size_t sw_close_rel = std::string::npos;
  for (size_t i = sw_open_rel; i < tail_from_while.size(); ++i) {
    if (tail_from_while[i] == '{') ++depth;
    else if (tail_from_while[i] == '}') {
      if (--depth == 0) {
        sw_close_rel = i;
        break;
      }
    }
  }
  if (sw_close_rel == std::string::npos) return false;

  static const std::regex kTail(R"(^\s*break;\s*\})");
  std::smatch m_tail;
  const std::string after_sw = tail_from_while.substr(sw_close_rel + 1);
  if (!std::regex_search(after_sw, m_tail, kTail)) return false;

  const size_t block_end = while_pos + sw_close_rel + 1 + static_cast<size_t>(m_tail.length());
  const std::string_view sw_body(text.data() + while_pos + sw_open_rel + 1, sw_close_rel - sw_open_rel - 1);

  static const std::regex kCase(R"(^case\s+(\d+)\s*:$)");
  static const std::regex kPcAssign(R"(^pc\s*=\s*(\d+)\s*;$)");

  // Split switch body into case blocks and validate strict forward-only control flow.
  std::vector<CaseBlock> cases;
  std::unordered_set<uint32_t> jump_targets;
  int brace_depth = 0;
  std::string pending_pc_target;
  bool seen_continue_after_pc = false;

  size_t line_start = 0;
  while (line_start < sw_body.size()) {
    size_t line_end = sw_body.find('\n', line_start);
    if (line_end == std::string_view::npos) line_end = sw_body.size();
    std::string_view raw_line = sw_body.substr(line_start, line_end - line_start);
    if (!raw_line.empty() && raw_line.back() == '\r') raw_line.remove_suffix(1);
    line_start = (line_end < sw_body.size()) ? line_end + 1 : line_end;

    const std::string_view tr = Trim(raw_line);
    if (tr.empty()) continue;

    // A statement inside a case after `pc = T; continue;` would need a flag guard; bail cleanly.
    const bool is_else = (tr == "else" || StartsWith(tr, "else ") || StartsWith(tr, "else{"));
    if (seen_continue_after_pc && tr != "}" && !is_else &&
        !(brace_depth == 0 && std::regex_match(tr.begin(), tr.end(), kCase))) {
      return false;
    }

    std::match_results<std::string_view::const_iterator> mc;
    if (brace_depth == 0 && std::regex_match(tr.begin(), tr.end(), mc, kCase)) {
      const uint32_t cid = static_cast<uint32_t>(std::stoul(mc[1].str()));
      if (!cases.empty() && cid <= cases.back().id) return false;
      CaseBlock cb;
      cb.id = cid;
      cases.push_back(std::move(cb));
      pending_pc_target.clear();
      seen_continue_after_pc = false;
      continue;
    }

    if (cases.empty()) return false;
    CaseBlock& cur = cases.back();

    // Reject nested breaks/continues that aren't the exact `pc = T; continue;` or top-level `break;`.
    if (tr == "continue;") {
      if (pending_pc_target.empty()) return false;
      pending_pc_target.clear();
      seen_continue_after_pc = true;
      continue;  // dropped: exiting the `if (pc == K)` block continues to the target guard
    }
    if (!pending_pc_target.empty()) return false;  // `pc = T;` must be immediately followed by `continue;`

    if (tr == "break;") {
      if (brace_depth != 0) return false;
      cur.lines.push_back(std::string(raw_line.substr(0, raw_line.find('b'))) + "pc = 0xFFFFFFFFu;");
      cur.has_branch_or_break = true;
      continue;
    }

    std::match_results<std::string_view::const_iterator> mp;
    if (std::regex_match(tr.begin(), tr.end(), mp, kPcAssign)) {
      const uint32_t tgt = static_cast<uint32_t>(std::stoul(mp[1].str()));
      if (tgt <= cur.id) return false;  // real backward/self loop: keep while (true)
      jump_targets.insert(tgt);
      pending_pc_target = mp[1].str();
      cur.has_branch_or_break = true;
      cur.lines.emplace_back(raw_line);
      continue;
    }

    if (ContainsStandalonePc(tr)) return false;
    if (tr == "}" && seen_continue_after_pc && brace_depth == 1) {
      // Closing the `if (...) { pc = T; continue; }` block; leave seen_continue_after_pc until
      // `else` or the next case label so any unrelated trailing statement causes a safe bailout.
    } else if (seen_continue_after_pc && (tr == "else" || StartsWith(tr, "else ") || StartsWith(tr, "else{"))) {
      seen_continue_after_pc = false;
    } else if (tr != "}") {
      seen_continue_after_pc = false;
    }

    cur.lines.emplace_back(raw_line);
    UpdateBraceDepth(tr, brace_depth);
    if (brace_depth < 0) return false;
  }

  if (cases.empty() || brace_depth != 0 || !pending_pc_target.empty()) return false;
  if (cases.front().id != 0) return false;

  // Group consecutive straight-line cases into runs so DXC sees only real branch/target blocks.
  struct Run {
    uint32_t entry_id = 0;
    uint32_t fallthrough_id = 0xFFFFFFFFu;
    std::vector<std::string> lines;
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
    for (const std::string& l : c.lines) cur_run.lines.push_back(l);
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
    for (const std::string& l : r.lines) {
      if (need_guard) replacement += "\t";
      replacement += l;
      replacement += '\n';
    }
    if (need_guard) {
      replacement += "\t}\n";
    }
  }

  // Only suppress `pc` assignment warning/overhead when the last line ended in break.
  std::string out;
  out.reserve(text.size() + replacement.size());
  out.append(text.data(), while_pos);
  out.append(replacement);
  out.append(text.data() + block_end, text.size() - block_end);
  text = std::move(out);
  return true;
}

}  // namespace gtav::native
