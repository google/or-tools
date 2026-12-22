// Copyright 2010-2025 Google LLC
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/flags/flag.h"
#include "absl/log/log.h"
#include "absl/random/random.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "google/protobuf/text_format.h"
#include "ortools/base/init_google.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/ls/routing_heuristics.h"
#include "ortools/sat/ls/routing_index.h"
#include "ortools/sat/ls/routing_search.h"
#include "ortools/sat/ls/scheduling_heuristics.h"
#include "ortools/sat/ls/scheduling_index.h"
#include "ortools/sat/ls/scheduling_search.h"
#include "ortools/sat/model.h"
#include "ortools/sat/presolve/cp_model_copy.h"
#include "ortools/sat/presolve/cp_model_postsolve.h"
#include "ortools/sat/presolve/cp_model_presolve.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/util/file_util.h"
#include "ortools/util/logging.h"
#include "ortools/util/time_limit.h"

ABSL_FLAG(std::string, input, "",
          "Path to input CpModelProto (.pb/.pb.gz/.pb.txt.gz).");
ABSL_FLAG(bool, enable_presolve, true, "Run CP-SAT presolve before analysis.");
ABSL_FLAG(double, presolve_time_limit, 10.0,
          "Presolve wall time limit (seconds).");
ABSL_FLAG(std::string, params, "",
          "SatParameters (text format) merged into the presolve parameters.");
ABSL_FLAG(bool, audit_scheduling, true,
          "Audit SchedulingIndex detection and residual constraints.");
ABSL_FLAG(bool, audit_routing, false,
          "Audit RoutingIndex detection and residual constraints.");
ABSL_FLAG(bool, run_heuristics, false,
          "Run scheduling first-solution heuristics and verify solutions.");
ABSL_FLAG(double, heuristics_time_limit, 2.0,
          "Time limit (seconds) for first-solution heuristics.");
ABSL_FLAG(bool, run_ls, false,
          "Run full scheduling local search (heuristics + LS improvement).");
ABSL_FLAG(double, ls_time_limit, 5.0,
          "Time limit (seconds) for scheduling local search.");
ABSL_FLAG(bool, emit_ui_json, false,
          "Emit LS_*_JSON event lines for the Web UI SSE streamer.");
ABSL_FLAG(int, seed, 1, "Random seed.");
ABSL_FLAG(int, dump_residual, 0,
          "Dump up to N residual constraints and objective.");
ABSL_FLAG(bool, dump_tasks, false,
          "Dump the detected scheduling tasks (start var, modes with literal "
          "and duration).");
ABSL_FLAG(std::string, dump_presolved, "",
          "If non-empty, write the presolved model (text format) to this "
          "file.");

namespace operations_research {
namespace sat {
namespace ls {
namespace {

std::string ConstraintTypeName(ConstraintProto::ConstraintCase c) {
  switch (c) {
    case ConstraintProto::kBoolOr:
      return "bool_or";
    case ConstraintProto::kBoolAnd:
      return "bool_and";
    case ConstraintProto::kAtMostOne:
      return "at_most_one";
    case ConstraintProto::kExactlyOne:
      return "exactly_one";
    case ConstraintProto::kBoolXor:
      return "bool_xor";
    case ConstraintProto::kIntDiv:
      return "int_div";
    case ConstraintProto::kIntMod:
      return "int_mod";
    case ConstraintProto::kIntProd:
      return "int_prod";
    case ConstraintProto::kLinMax:
      return "lin_max";
    case ConstraintProto::kLinear:
      return "linear";
    case ConstraintProto::kAllDiff:
      return "all_diff";
    case ConstraintProto::kElement:
      return "element";
    case ConstraintProto::kCircuit:
      return "circuit";
    case ConstraintProto::kRoutes:
      return "routes";
    case ConstraintProto::kTable:
      return "table";
    case ConstraintProto::kAutomaton:
      return "automaton";
    case ConstraintProto::kInverse:
      return "inverse";
    case ConstraintProto::kReservoir:
      return "reservoir";
    case ConstraintProto::kInterval:
      return "interval";
    case ConstraintProto::kNoOverlap:
      return "no_overlap";
    case ConstraintProto::kNoOverlap2D:
      return "no_overlap_2d";
    case ConstraintProto::kCumulative:
      return "cumulative";
    default:
      return "other";
  }
}

int RunAudit() {
  const std::string path = absl::GetFlag(FLAGS_input);
  if (path.empty()) {
    std::cerr << "Error: --input is required.\n";
    return 1;
  }

  CpModelProto input_model;
  if (const absl::Status status = ReadFileToProto(path, &input_model);
      !status.ok()) {
    std::cerr << "Error: failed to read " << path << ": " << status << "\n";
    return 1;
  }

  CpModelProto presolved;
  CpModelProto mapping;
  std::vector<int> postsolve_mapping;
  CpSolverStatus status = CpSolverStatus::UNKNOWN;
  const bool emit_ui = absl::GetFlag(FLAGS_emit_ui_json);

  auto escape_json_str = [](const std::string& s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (const char ch : s) {
      if (ch == '"' || ch == '\\') out.push_back('\\');
      if (static_cast<unsigned char>(ch) >= 0x20) out.push_back(ch);
    }
    return out;
  };
  auto model_stats_json = [&](const CpModelProto& m) {
    absl::flat_hash_map<std::string, int> counts;
    for (int c = 0; c < m.constraints_size(); ++c) {
      ++counts[ConstraintTypeName(m.constraints(c).constraint_case())];
    }
    std::vector<std::pair<int, std::string>> sorted;
    sorted.reserve(counts.size());
    for (const auto& [k, v] : counts) sorted.push_back({-v, k});
    std::sort(sorted.begin(), sorted.end());
    std::string js =
        absl::StrCat("{\"vars\":", m.variables_size(),
                     ",\"cts\":", m.constraints_size(), ",\"types\":{");
    for (size_t i = 0; i < sorted.size(); ++i) {
      if (i > 0) js.push_back(',');
      absl::StrAppend(&js, "\"", sorted[i].second, "\":", -sorted[i].first);
    }
    js += "}}";
    return js;
  };

  absl::flat_hash_map<std::string, int> presolve_rules;
  int affine_relations = 0;
  const absl::Time t_presolve_start = absl::Now();

  if (absl::GetFlag(FLAGS_enable_presolve)) {
    SatParameters params;
    if (!absl::GetFlag(FLAGS_params).empty() &&
        !google::protobuf::TextFormat::MergeFromString(
            absl::GetFlag(FLAGS_params), &params)) {
      std::cerr << "Error: cannot parse --params\n";
      return 1;
    }
    params.set_cp_model_presolve(true);
    params.set_max_time_in_seconds(absl::GetFlag(FLAGS_presolve_time_limit));
    Model sat_model;
    *sat_model.GetOrCreate<SatParameters>() = params;
    SolverLogger* logger = sat_model.GetOrCreate<SolverLogger>();
    if (emit_ui) {
      logger->EnableLogging(true);
      logger->SetLogToStdOut(false);
      logger->AddInfoLoggingCallback([&](const std::string& msg) {
        const std::string_view sv(msg);
        const size_t rpos = sv.find("- rule '");
        if (rpos != std::string_view::npos) {
          const size_t start = rpos + 8;
          const size_t end = sv.find("' was applied ", start);
          if (end != std::string_view::npos) {
            const std::string name(sv.substr(start, end - start));
            const size_t num_start = end + 14;
            const size_t num_end = sv.find(' ', num_start);
            int cnt = 0;
            if (num_end != std::string_view::npos &&
                absl::SimpleAtoi(sv.substr(num_start, num_end - num_start),
                                 &cnt)) {
              presolve_rules[name] += cnt;
            }
          }
          return;
        }
        const size_t apos = sv.find(" affine relations were detected.");
        if (apos != std::string_view::npos) {
          const size_t dash = sv.rfind("- ", apos);
          if (dash != std::string_view::npos) {
            int cnt = 0;
            if (absl::SimpleAtoi(sv.substr(dash + 2, apos - (dash + 2)),
                                 &cnt)) {
              affine_relations = cnt;
            }
          }
        }
      });
    } else {
      logger->EnableLogging(false);
    }
    sat_model.GetOrCreate<TimeLimit>()->ResetLimitFromParameters(params);

    const CopyStatus copy_st = CopyModel(
        input_model, /*clear_internal_fields=*/true, &presolved, &sat_model);
    if (copy_st.unsat()) {
      std::cout << "STATUS=INFEASIBLE\n";
      return 0;
    }
    if (copy_st.time_limit_reached()) {
      std::cout << "STATUS=PRESOLVE_TIMEOUT\n";
      return 0;
    }
    auto ctx =
        std::make_unique<PresolveContext>(&sat_model, &presolved, &mapping);
    status = PresolveCpModel(ctx.get(), &postsolve_mapping);
    if (emit_ui) {
      const double presolve_s =
          absl::ToDoubleSeconds(absl::Now() - t_presolve_start);
      std::vector<std::pair<int, std::string>> sorted_rules;
      int total_apps = 0;
      for (const auto& [name, cnt] : presolve_rules) {
        total_apps += cnt;
        sorted_rules.push_back({-cnt, name});
      }
      std::sort(sorted_rules.begin(), sorted_rules.end());
      std::cout << "LS_PRESOLVE_JSON {\"enabled\":true,\"time_s\":"
                << presolve_s << ",\"affine_relations\":" << affine_relations
                << ",\"num_rules\":" << sorted_rules.size()
                << ",\"total_rule_apps\":" << total_apps
                << ",\"before\":" << model_stats_json(input_model)
                << ",\"after\":" << model_stats_json(presolved)
                << ",\"rules\":[";
      const size_t lim = std::min<size_t>(sorted_rules.size(), 30);
      for (size_t i = 0; i < lim; ++i) {
        if (i > 0) std::cout << ",";
        std::cout << "[\"" << escape_json_str(sorted_rules[i].second) << "\","
                  << -sorted_rules[i].first << "]";
      }
      std::cout << "]}\n" << std::flush;
    }
    if (!absl::GetFlag(FLAGS_dump_presolved).empty()) {
      std::ofstream(absl::GetFlag(FLAGS_dump_presolved))
          << presolved.DebugString();
    }
    if (status == CpSolverStatus::OPTIMAL ||
        status == CpSolverStatus::FEASIBLE) {
      std::cout << "STATUS=PRESOLVED_SOLVED\n";
      return 0;
    }
    if (status == CpSolverStatus::INFEASIBLE) {
      std::cout << "STATUS=INFEASIBLE\n";
      return 0;
    }
    if (sat_model.GetOrCreate<TimeLimit>()->LimitReached()) {
      std::cout << "STATUS=PRESOLVE_TIMEOUT\n";
      return 0;
    }
  } else {
    presolved = input_model;
    if (emit_ui) {
      std::cout
          << "LS_PRESOLVE_JSON {\"enabled\":false,\"time_s\":0"
          << ",\"affine_relations\":0,\"num_rules\":0,\"total_rule_apps\":0"
          << ",\"before\":" << model_stats_json(input_model)
          << ",\"after\":" << model_stats_json(presolved) << ",\"rules\":[]}\n"
          << std::flush;
    }
  }

  if (absl::GetFlag(FLAGS_audit_routing)) {
    RoutingIndex ridx;
    ridx.Build(presolved);
    absl::flat_hash_map<std::string, int> r_res_counts;
    for (int c = 0; c < presolved.constraints_size(); ++c) {
      if (!ridx.is_residual_constraint()[c]) continue;
      const ConstraintProto& ct = presolved.constraints(c);
      std::string key = ConstraintTypeName(ct.constraint_case());
      if (HasEnforcementLiteral(ct)) key = absl::StrCat("enf_", key);
      ++r_res_counts[key];
    }
    std::string r_res_str;
    for (const auto& [k, v] : r_res_counts) {
      if (!r_res_str.empty()) r_res_str += ",";
      absl::StrAppend(&r_res_str, k, ":", v);
    }
    std::cout << "STATUS=OK " << ridx.SummaryString() << " res_types=["
              << r_res_str << "]";
    if (absl::GetFlag(FLAGS_run_ls) && ridx.is_valid()) {
      const absl::Time t0 = absl::Now();
      std::mt19937_64 rng(absl::GetFlag(FLAGS_seed));
      TimeLimit ls_tl(absl::GetFlag(FLAGS_ls_time_limit));
      RoutingLocalSearchEngine engine(ridx);
      const bool ui_json = absl::GetFlag(FLAGS_emit_ui_json);
      if (ui_json) {
        std::cout << "\nLS_META_JSON {\"domain\":\"routing\",\"nodes\":"
                  << ridx.primary_graph().num_nodes
                  << ",\"arcs\":" << ridx.primary_graph().arcs.size()
                  << ",\"vehicles\":" << ridx.primary_graph().num_vehicles
                  << ",\"dims\":" << ridx.dimensions().size()
                  << ",\"residual\":" << ridx.num_residual_constraints()
                  << ",\"pure\":" << (ridx.is_pure() ? "true" : "false")
                  << "}\n"
                  << std::flush;
      }
      auto compute_outer_obj = [&](const std::vector<int64_t>& pres_sol,
                                   bool* post_ok) -> double {
        if (absl::GetFlag(FLAGS_enable_presolve)) {
          std::vector<int64_t> orig_sol = pres_sol;
          PostsolveResponse(input_model.variables_size(), mapping,
                            postsolve_mapping, &orig_sol);
          *post_ok = SolutionIsFeasible(input_model, orig_sol);
          if (input_model.has_objective()) {
            return ScaleObjectiveValue(
                input_model.objective(),
                ComputeInnerObjective(input_model.objective(), orig_sol));
          }
          return 0.0;
        }
        *post_ok = SolutionIsFeasible(presolved, pres_sol);
        if (presolved.has_objective()) {
          return ScaleObjectiveValue(
              presolved.objective(),
              ComputeInnerObjective(presolved.objective(), pres_sol));
        }
        return 0.0;
      };
      RoutingSearchCallbacks cbs;
      double init_obj = 0.0;
      bool have_init = false;
      cbs.on_solution = [&](const RoutingIncumbent& inc) {
        bool post_ok = true;
        const double obj = compute_outer_obj(inc.verified_solution, &post_ok);
        const double sec = absl::ToDoubleSeconds(absl::Now() - t0);
        if (!have_init) {
          have_init = true;
          init_obj = obj;
        }
        if (ui_json) {
          std::cout << "LS_TRACE_JSON {\"t\":" << sec << ",\"obj\":" << obj
                    << ",\"iter\":" << inc.iterations << ",\"src\":\""
                    << inc.source
                    << "\",\"post_ok\":" << (post_ok ? "true" : "false")
                    << "}\n";
          std::cout << "LS_SOLUTION_JSON {\"domain\":\"routing\",\"obj\":"
                    << obj << ",\"nodes\":" << ridx.primary_graph().num_nodes
                    << ",\"routes\":[";
          bool first_r = true;
          for (int p = 0; p < inc.state.num_paths(); ++p) {
            if (inc.state.path_num_visits(p) == 0) continue;
            if (!first_r) std::cout << ",";
            first_r = false;
            std::cout << "[";
            const auto nodes = inc.state.PathNodes(p);
            for (size_t i = 0; i < nodes.size(); ++i) {
              if (i > 0) std::cout << ",";
              std::cout << nodes[i];
            }
            std::cout << "]";
          }
          std::cout << "]}\n" << std::flush;
        }
      };
      engine.RunSearch(rng, &ls_tl, cbs);
      const double ms = absl::ToDoubleMilliseconds(absl::Now() - t0);
      if (engine.has_incumbent()) {
        bool post_ok = true;
        const double final_obj = compute_outer_obj(
            engine.best_incumbent().verified_solution, &post_ok);
        if (ui_json) {
          std::cout << "LS_FINAL_JSON {\"status\":\"FEASIBLE\",\"engine\":\""
                    << engine.stats().engine_name
                    << "\",\"init_obj\":" << init_obj
                    << ",\"obj\":" << final_obj
                    << ",\"iter\":" << engine.stats().iterations
                    << ",\"evals\":" << engine.stats().moves_evaluated
                    << ",\"impr\":" << engine.stats().improvements
                    << ",\"post_ok\":" << (post_ok ? "true" : "false")
                    << ",\"ms\":" << ms << "}\n"
                    << std::flush;
        }
        std::cout << " LS=FOUND engine=" << engine.stats().engine_name
                  << " init_obj=" << init_obj << " final_obj=" << final_obj
                  << " iters=" << engine.stats().iterations
                  << " evals=" << engine.stats().moves_evaluated
                  << " impr=" << engine.stats().improvements
                  << " post_ok=" << (post_ok ? 1 : 0) << " ls_ms=" << ms;
      } else {
        if (ui_json) {
          std::cout << "LS_FINAL_JSON {\"status\":\"UNKNOWN\",\"ms\":" << ms
                    << "}\n"
                    << std::flush;
        }
        std::cout << " LS=NONE ls_ms=" << ms;
      }
    } else if (absl::GetFlag(FLAGS_run_heuristics) && ridx.is_valid()) {
      const absl::Time t0 = absl::Now();
      std::mt19937_64 rng(absl::GetFlag(FLAGS_seed));
      TimeLimit h_tl(absl::GetFlag(FLAGS_heuristics_time_limit));
      const std::vector<RoutingHeuristicResult> results =
          RunRoutingFirstSolutionPortfolio(ridx, rng, &h_tl);
      const double ms = absl::ToDoubleMilliseconds(absl::Now() - t0);
      if (!results.empty()) {
        const auto& best = results[0];
        double orig_obj = static_cast<double>(best.inner_objective);
        bool postsolve_ok = true;
        if (absl::GetFlag(FLAGS_enable_presolve)) {
          std::vector<int64_t> orig_sol = best.verified_solution;
          PostsolveResponse(input_model.variables_size(), mapping,
                            postsolve_mapping, &orig_sol);
          postsolve_ok = SolutionIsFeasible(input_model, orig_sol);
          if (input_model.has_objective()) {
            orig_obj = ScaleObjectiveValue(
                input_model.objective(),
                ComputeInnerObjective(input_model.objective(), orig_sol));
          }
        } else if (presolved.has_objective()) {
          orig_obj = ScaleObjectiveValue(
              presolved.objective(),
              ComputeInnerObjective(presolved.objective(),
                                    best.verified_solution));
        }
        std::cout << " HEUR=FOUND n_sol=" << results.size()
                  << " best_heur=" << best.heuristic_name << " obj=" << orig_obj
                  << " post_ok=" << (postsolve_ok ? 1 : 0) << " h_ms=" << ms;
      } else {
        std::cout << " HEUR=NONE h_ms=" << ms;
      }
    }
    std::cout << "\n";
    const int dump_n = absl::GetFlag(FLAGS_dump_residual);
    if (dump_n > 0) {
      if (presolved.has_objective()) {
        std::cout << "OBJ: " << presolved.objective().ShortDebugString()
                  << "\n";
      }
      int shown = 0;
      for (int c = 0; c < presolved.constraints_size() && shown < dump_n; ++c) {
        if (!ridx.is_residual_constraint()[c]) continue;
        std::cout << "RES[" << c
                  << "]: " << presolved.constraints(c).ShortDebugString()
                  << "\n";
        ++shown;
      }
    }
    return 0;
  }

  SchedulingIndex index;
  index.Build(presolved);

  absl::flat_hash_map<std::string, int> res_counts;
  int num_res_obj_vars = 0;
  for (int v = 0; v < presolved.variables_size(); ++v) {
    if (v < static_cast<int>(index.objective().residual_obj_coeffs.size()) &&
        index.objective().residual_obj_coeffs[v] != 0) {
      ++num_res_obj_vars;
    }
  }
  for (int c = 0; c < presolved.constraints_size(); ++c) {
    if (!index.is_residual_constraint()[c]) continue;
    const ConstraintProto& ct = presolved.constraints(c);
    std::string key = ConstraintTypeName(ct.constraint_case());
    if (HasEnforcementLiteral(ct)) key = absl::StrCat("enf_", key);
    ++res_counts[key];
  }

  std::string res_str;
  for (const auto& [k, v] : res_counts) {
    if (!res_str.empty()) res_str += ",";
    absl::StrAppend(&res_str, k, ":", v);
  }

  if (absl::GetFlag(FLAGS_dump_tasks)) {
    for (int t = 0; t < index.num_tasks(); ++t) {
      const TaskPrimitive& task = index.tasks()[t];
      std::cout << "TASK[" << t << "] start_var=" << task.start.var;
      for (const TaskMode& mode : task.modes) {
        std::cout << " (lit=" << mode.mode_lit << " d=" << mode.duration << ")";
      }
      std::cout << "\n";
    }
  }
  std::cout << "STATUS=OK " << index.SummaryString()
            << " max_lag=" << (index.has_max_lag() ? 1 : 0)
            << " setup=" << (index.has_setup_circuits() ? 1 : 0)
            << " mm=" << (index.has_multi_mode() ? 1 : 0)
            << " opt=" << (index.has_optional_tasks() ? 1 : 0)
            << " holey=" << (index.has_holey_start_domains() ? 1 : 0)
            << " res_obj=" << num_res_obj_vars << " res_types=[" << res_str
            << "]";
  if (absl::GetFlag(FLAGS_run_ls)) {
    const absl::Time t0 = absl::Now();
    std::mt19937_64 rng(absl::GetFlag(FLAGS_seed));
    TimeLimit ls_tl(absl::GetFlag(FLAGS_ls_time_limit));
    SchedulingLocalSearchEngine engine(index);

    const bool ui_json = absl::GetFlag(FLAGS_emit_ui_json);
    if (ui_json) {
      std::cout << "LS_META_JSON {\"domain\":\"scheduling\",\"tasks\":"
                << index.num_tasks() << ",\"machines\":" << index.num_machines()
                << ",\"cumulatives\":" << index.num_active_cumulatives()
                << ",\"precedences\":" << index.precedences().size()
                << ",\"residual\":" << index.num_residual_constraints()
                << ",\"pure\":" << (index.is_pure() ? "true" : "false")
                << ",\"has_makespan\":"
                << (index.objective().has_makespan ? "true" : "false")
                << ",\"has_setup\":"
                << (index.has_setup_circuits() ? "true" : "false")
                << ",\"has_max_lag\":"
                << (index.has_max_lag() ? "true" : "false") << "}\n"
                << std::flush;
    }

    auto compute_outer_obj = [&](const std::vector<int64_t>& pres_sol,
                                 bool* post_ok) -> double {
      if (absl::GetFlag(FLAGS_enable_presolve)) {
        std::vector<int64_t> orig_sol = pres_sol;
        PostsolveResponse(input_model.variables_size(), mapping,
                          postsolve_mapping, &orig_sol);
        *post_ok = SolutionIsFeasible(input_model, orig_sol);
        if (input_model.has_objective()) {
          return ScaleObjectiveValue(
              input_model.objective(),
              ComputeInnerObjective(input_model.objective(), orig_sol));
        }
        return 0.0;
      }
      *post_ok = SolutionIsFeasible(presolved, pres_sol);
      if (presolved.has_objective()) {
        return ScaleObjectiveValue(
            presolved.objective(),
            ComputeInnerObjective(presolved.objective(), pres_sol));
      }
      return 0.0;
    };

    SchedulingSearchCallbacks cbs;
    double init_obj = 0.0;
    bool have_init = false;
    cbs.on_solution = [&](const SchedulingIncumbent& inc) {
      bool post_ok = true;
      const double obj = compute_outer_obj(inc.verified_solution, &post_ok);
      const double sec = absl::ToDoubleSeconds(absl::Now() - t0);
      if (!have_init) {
        have_init = true;
        init_obj = obj;
      }
      if (ui_json) {
        std::cout << "LS_TRACE_JSON {\"t\":" << sec << ",\"obj\":" << obj
                  << ",\"mk\":" << inc.makespan
                  << ",\"iter\":" << inc.iterations << ",\"src\":\""
                  << inc.source
                  << "\",\"post_ok\":" << (post_ok ? "true" : "false") << "}\n";
        // Also emit compact Gantt tasks for live canvas visualization (capped
        // at 600 tasks for UI responsiveness).
        std::cout << "LS_SOLUTION_JSON {\"domain\":\"scheduling\",\"obj\":"
                  << obj << ",\"mk\":" << inc.makespan << ",\"tasks\":[";
        const int cap = std::min<int>(index.num_tasks(), 600);
        for (int t = 0; t < cap; ++t) {
          if (t > 0) std::cout << ",";
          const auto& tm = index.tasks()[t].modes[inc.task_modes[t]];
          const int mach = tm.machines.empty() ? -1 : tm.machines[0];
          std::cout << "{\"id\":" << t << ",\"s\":" << inc.task_starts[t]
                    << ",\"d\":" << tm.duration << ",\"m\":" << mach
                    << ",\"mode\":" << inc.task_modes[t] << "}";
        }
        std::cout << "]}\n" << std::flush;
      }
    };

    engine.RunSearch(rng, &ls_tl, cbs);
    const double ms = absl::ToDoubleMilliseconds(absl::Now() - t0);
    if (engine.has_incumbent()) {
      bool post_ok = true;
      const double final_obj = compute_outer_obj(
          engine.best_incumbent().verified_solution, &post_ok);
      if (ui_json) {
        std::cout << "LS_FINAL_JSON {\"status\":\"FEASIBLE\",\"engine\":\""
                  << engine.stats().engine_name
                  << "\",\"init_obj\":" << init_obj << ",\"obj\":" << final_obj
                  << ",\"iter\":" << engine.stats().iterations
                  << ",\"evals\":" << engine.stats().moves_evaluated
                  << ",\"impr\":" << engine.stats().improvements
                  << ",\"post_ok\":" << (post_ok ? "true" : "false")
                  << ",\"ms\":" << ms << "}\n"
                  << std::flush;
      }
      std::cout << " LS=FOUND engine=" << engine.stats().engine_name
                << " init_obj=" << init_obj << " final_obj=" << final_obj
                << " iters=" << engine.stats().iterations
                << " evals=" << engine.stats().moves_evaluated
                << " impr=" << engine.stats().improvements
                << " post_ok=" << (post_ok ? 1 : 0) << " ls_ms=" << ms;
    } else {
      if (ui_json) {
        std::cout << "LS_FINAL_JSON {\"status\":\"UNKNOWN\",\"ms\":" << ms
                  << "}\n"
                  << std::flush;
      }
      std::cout << " LS=NONE ls_ms=" << ms;
    }
  } else if (absl::GetFlag(FLAGS_run_heuristics)) {
    const absl::Time t0 = absl::Now();
    std::mt19937_64 rng(absl::GetFlag(FLAGS_seed));
    TimeLimit h_tl(absl::GetFlag(FLAGS_heuristics_time_limit));
    const std::vector<SchedulingHeuristicResult> results =
        RunSchedulingFirstSolutionPortfolio(index, rng, &h_tl);
    const double ms = absl::ToDoubleMilliseconds(absl::Now() - t0);
    if (!results.empty()) {
      const auto& best = results[0];
      double orig_obj = static_cast<double>(best.inner_objective);
      bool postsolve_ok = true;
      if (absl::GetFlag(FLAGS_enable_presolve)) {
        std::vector<int64_t> orig_sol = best.verified_solution;
        PostsolveResponse(input_model.variables_size(), mapping,
                          postsolve_mapping, &orig_sol);
        postsolve_ok = SolutionIsFeasible(input_model, orig_sol);
        if (input_model.has_objective()) {
          orig_obj = ScaleObjectiveValue(
              input_model.objective(),
              ComputeInnerObjective(input_model.objective(), orig_sol));
        }
      } else if (presolved.has_objective()) {
        orig_obj =
            ScaleObjectiveValue(presolved.objective(),
                                ComputeInnerObjective(presolved.objective(),
                                                      best.verified_solution));
      }
      std::cout << " HEUR=FOUND n_sol=" << results.size()
                << " best_heur=" << best.heuristic_name
                << " inner_obj=" << best.inner_objective << " obj=" << orig_obj
                << " post_ok=" << (postsolve_ok ? 1 : 0) << " h_ms=" << ms;
    } else {
      std::cout << " HEUR=NONE h_ms=" << ms;
      if (absl::GetFlag(FLAGS_dump_residual) > 0) {
        std::vector<int> modes;
        const bool m_ok = SelectFeasibleModes(
            index, ModeSelectionStrategy::kMinNonRenewable, rng,
            /*time_limit=*/nullptr, &modes);
        std::cout << "\nDEBUG_FAIL: SelectFeasibleModes(MinNR)=" << m_ok;
        if (m_ok) {
          std::vector<uint8_t> act(index.num_tasks(), 1);
          std::vector<int> order(index.num_tasks());
          for (int i = 0; i < index.num_tasks(); ++i) order[i] = i;
          std::vector<int64_t> starts;
          // Build simple topo order via Kahn.
          std::vector<int> indeg(index.num_tasks(), 0);
          std::vector<std::vector<int>> adj(index.num_tasks());
          for (const auto& p : index.precedences()) {
            adj[p.from_task].push_back(p.to_task);
            ++indeg[p.to_task];
          }
          std::vector<int> topo;
          for (int i = 0; i < index.num_tasks(); ++i) {
            if (indeg[i] == 0) topo.push_back(i);
          }
          for (size_t q = 0; q < topo.size(); ++q) {
            for (const int v : adj[topo[q]]) {
              if (--indeg[v] == 0) topo.push_back(v);
            }
          }
          const bool sgs_ok = DecodeSerialSgs(index, topo, modes, act, &starts);
          std::cout << " DecodeSerialSgs=" << sgs_ok;
          if (sgs_ok) {
            std::vector<int64_t> sol;
            const bool w_ok = index.WriteSolution(starts, modes, act, {}, &sol);
            std::cout << " WriteSolution=" << w_ok;
            if (w_ok) {
              for (int v = 0; v < presolved.variables_size(); ++v) {
                if (!ReadDomainFromProto(presolved.variables(v))
                         .Contains(sol[v])) {
                  std::cout
                      << "\n  BAD_VAR[" << v << "]=" << sol[v]
                      << " dom=" << ReadDomainFromProto(presolved.variables(v));
                }
              }
              for (int c = 0; c < presolved.constraints_size(); ++c) {
                if (!ConstraintIsFeasible(presolved, presolved.constraints(c),
                                          sol)) {
                  std::cout
                      << "\n  BAD_CT[" << c
                      << "]: " << presolved.constraints(c).ShortDebugString();
                }
              }
            }
          }
        }
      }
    }
  }
  std::cout << "\n";
  const int dump_n = absl::GetFlag(FLAGS_dump_residual);
  if (dump_n > 0) {
    if (presolved.has_objective()) {
      std::cout << "OBJ: " << presolved.objective().ShortDebugString() << "\n";
    }
    int shown = 0;
    for (int c = 0; c < presolved.constraints_size() && shown < dump_n; ++c) {
      if (!index.is_residual_constraint()[c]) continue;
      std::cout << "RES[" << c
                << "]: " << presolved.constraints(c).ShortDebugString() << "\n";
      ++shown;
    }
  }
  return 0;
}

}  // namespace
}  // namespace ls
}  // namespace sat
}  // namespace operations_research

int main(int argc, char** argv) {
  InitGoogle(argv[0], &argc, &argv, true);
  return operations_research::sat::ls::RunAudit();
}
