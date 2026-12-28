#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <streambuf>
#include <string>
#include <utility>
#include <vector>

#include "change_planner/cli/commands.hpp"
#include "change_planner/core/json.hpp"
#include "change_planner/core/utf8.hpp"
#include "change_planner/persist/artifact.hpp"
#include "tests/support/fixtures.hpp"
#include "tests/support/test_framework.hpp"

using namespace cplan_test;
using cplan::cli::CommandResult;
using cplan::cli::ExitCode;

namespace {

// Several builds may run this program at once: the clock keeps their folders apart.
class Scratch {
 public:
  explicit Scratch(const std::string& tag)
      : path_(make_scratch_directory(
            "contract-" + tag + "-" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {}
  Scratch(const Scratch&) = delete;
  Scratch& operator=(const Scratch&) = delete;
  ~Scratch() { remove_scratch_directory(path_); }
  std::string file(const std::string& name) const { return path_ + "/" + name; }
  const std::string& path() const { return path_; }

 private:
  std::string path_;
};

std::string data_path(const std::string& name) {
  return std::string(CPLAN_EXAMPLE_DATA_DIR) + "/" + name;
}

std::string request_path() { return data_path("ladder-request.json"); }

CommandResult run(const std::vector<std::string>& arguments, bool json = false) {
  cplan::cli::GlobalOptions options;
  options.json = json;
  return cplan::cli::run_command(arguments, options);
}

// Plans the shipped example into an artifact and returns its path.
std::string planned_artifact(const Scratch& scratch) {
  const std::string path = scratch.file("prior.cplan");
  const CommandResult planned = run({"plan", "--input", request_path(), "--out", path});
  CPLAN_REQUIRE(planned.code == ExitCode::success);
  return path;
}

// The shipped example with a target that was authored for another generation.
std::string stale_request(const Scratch& scratch) {
  const std::vector<std::byte> bytes = read_file_bytes(request_path());
  std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  const std::string member = "\"basedOnGeneration\": ";
  const std::size_t position = text.find(member);
  CPLAN_REQUIRE(position != std::string::npos);
  text.insert(position + member.size(), "9");
  const std::string path = scratch.file("stale.json");
  std::ofstream stream(path, std::ios::binary);
  stream << text;
  stream.close();
  CPLAN_REQUIRE(stream.good());
  return path;
}

// A stream buffer that takes nothing, as a full disk or a closed pipe does.
class RefusingBuffer final : public std::streambuf {};

class RedirectedOutput {
 public:
  explicit RedirectedOutput(std::streambuf* target) : previous_(std::cout.rdbuf(target)) {}
  RedirectedOutput(const RedirectedOutput&) = delete;
  RedirectedOutput& operator=(const RedirectedOutput&) = delete;
  ~RedirectedOutput() {
    std::cout.rdbuf(previous_);
    std::cout.clear();
  }

 private:
  std::streambuf* previous_;
};

}  // namespace

// `plan --verify` read the plan of a run that had refused, which ended the program
// instead of reporting the refusal with exit code 1.
CPLAN_TEST(contract, verify_reports_a_refusal) {
  const Scratch scratch("verify");
  const std::string stale = stale_request(scratch);
  const std::string artifact = scratch.file("plan.cplan");
  const CommandResult text = run({"plan", "--input", stale, "--verify", "--out", artifact});
  CPLAN_CHECK(text.code == ExitCode::refused);
  CPLAN_CHECK(text.output.find("stale") != std::string::npos);
  CPLAN_CHECK(!std::filesystem::exists(artifact));

  const CommandResult json = run({"plan", "--input", stale, "--verify"}, true);
  CPLAN_CHECK(json.code == ExitCode::refused);
  const auto document = cplan::parse_json(json.output);
  CPLAN_REQUIRE_OK(document);
  const cplan::JsonValue* outcome = document.value().find("outcome");
  CPLAN_CHECK(outcome != nullptr && outcome->as_string() == "refused");
}

// A misspelt mode replanned forwards and reported success, although a rollback
// had been asked for.
CPLAN_TEST(contract, an_unknown_mode_is_a_usage_error) {
  const Scratch scratch("mode");
  const std::string prior = planned_artifact(scratch);
  const std::string observed = data_path("observed-partial.json");
  for (const char* mode : {"rollbck", "Rollback", ""}) {
    const CommandResult result =
        run({"replan", "--plan", prior, "--observed", observed, "--input", request_path(),
             std::string("--mode=") + mode, "--out", scratch.file("next.cplan")});
    CPLAN_CHECK(result.code == ExitCode::usage);
    CPLAN_CHECK(!std::filesystem::exists(scratch.file("next.cplan")));
  }
  const CommandResult replanned = run({"replan", "--plan", prior, "--observed", observed, "--input",
                                       request_path(), "--mode", "replan"});
  CPLAN_CHECK(replanned.code == ExitCode::success);
  CPLAN_CHECK(replanned.output.find("(replan lineage)") != std::string::npos);
}

// Options nobody reads were dropped: a misspelt --exhaustive passed as the weaker
// check, `replan --verify` as a verification, and the first of two inputs vanished.
CPLAN_TEST(contract, an_option_nobody_reads_is_a_usage_error) {
  const Scratch scratch("options");
  const std::string prior = planned_artifact(scratch);
  CPLAN_CHECK(run({"validate", "--plan", prior, "--input", request_path(), "--exhaustve"}).code ==
              ExitCode::usage);
  CPLAN_CHECK(run({"replan", "--plan", prior, "--observed", data_path("observed-partial.json"),
                   "--input", request_path(), "--verify"})
                  .code == ExitCode::usage);
  CPLAN_CHECK(run({"why-rejected", "--input", request_path(), "--window-shift"}).code ==
              ExitCode::usage);
  const CommandResult twice =
      run({"plan", "--input", scratch.file("absent.json"), "--input", request_path()});
  CPLAN_CHECK(twice.code == ExitCode::usage);
  CPLAN_CHECK(twice.error.find("--input") != std::string::npos);

  // Documented: `--json=true` is no switch, and no error either.
  const CommandResult version = run({"version", "--json=true"});
  CPLAN_CHECK(version.code == ExitCode::success);
  CPLAN_CHECK(version.output.find("artifact format 1") != std::string::npos);
  CPLAN_CHECK(run({"inspect", "--plan", prior, "--json=true"}).code == ExitCode::success);
}

// `--verify=false` verified, `--window-shift=false` allowed the shift.
CPLAN_TEST(contract, a_switch_set_to_false_stays_off) {
  const CommandResult off = run({"plan", "--input", request_path(), "--verify=false"});
  CPLAN_CHECK(off.code == ExitCode::success);
  CPLAN_CHECK(off.output.find("step application(s) across") == std::string::npos);
  const CommandResult on = run({"plan", "--input", request_path(), "--verify=true"});
  CPLAN_CHECK(on.code == ExitCode::success);
  CPLAN_CHECK(on.output.find("step application(s) across") != std::string::npos);
}

// A label typed in the code page of the system went into the artifact as it was:
// "wrote artifact", exit code 0, and no command could read the file again.
CPLAN_TEST(contract, a_label_outside_ascii_leaves_a_readable_artifact) {
  const Scratch scratch("label");
  const std::string artifact = scratch.file("plan.cplan");
  const CommandResult planned = run(
      {"plan", "--input", request_path(), "--label", "\xC4nderung", "--out", artifact}, true);
  if (planned.code == ExitCode::success) {
    const auto loaded = cplan::read_plan_artifact(artifact);
    CPLAN_REQUIRE_OK(loaded);
    CPLAN_CHECK(cplan::is_valid_utf8(loaded.value().plan.label));
    CPLAN_CHECK(!loaded.value().plan.label.empty());
    CPLAN_CHECK_OK(cplan::parse_json(planned.output));
  } else {
    // Text that belongs to no encoding the system knows is refused.
    CPLAN_CHECK(planned.code == ExitCode::usage);
    CPLAN_CHECK(!std::filesystem::exists(artifact));
  }

  const CommandResult utf8 = run({"plan", "--input", request_path(), "--label",
                                  "\xC3\x84nderung", "--out", scratch.file("utf8.cplan")});
  CPLAN_CHECK(utf8.code == ExitCode::success);
  const auto loaded = cplan::read_plan_artifact(scratch.file("utf8.cplan"));
  CPLAN_REQUIRE_OK(loaded);
  CPLAN_CHECK_EQ(loaded.value().plan.label, std::string("\xC3\x84nderung"));
}

#if defined(_MSC_VER) || !defined(_WIN32)
// --json is documented as one JSON document; a path outside ASCII made it none.
CPLAN_TEST(contract, json_output_is_json_for_every_path) {
  const Scratch scratch("paths");
  const std::string artifact = scratch.file("pl\xE4n.cplan");
  const CommandResult planned =
      run({"plan", "--input", request_path(), "--out", artifact}, true);
  CPLAN_CHECK_OK(cplan::parse_json(planned.output));
  {
    std::ofstream stream(scratch.file("k\xE4putt.cplan"), std::ios::binary);
    stream << "no artifact";
  }
  const CommandResult scanned = run({"scan", "--directory", scratch.path()}, true);
  const auto document = cplan::parse_json(scanned.output);
  CPLAN_REQUIRE_OK(document);
  const cplan::JsonValue* entries = document.value().find("entries");
  CPLAN_REQUIRE(entries != nullptr);
  CPLAN_CHECK_GE(entries->size(), std::size_t{1});
}
#endif

// The result was lost, the exit code said success.
CPLAN_TEST(contract, output_that_cannot_be_written_is_no_success) {
  std::string program = "cplan";
  std::string command = "version";
  std::string quiet = "--quiet";
  char* arguments[] = {program.data(), command.data(), quiet.data()};
  int code = -1;
  {
    RefusingBuffer refusing;
    const RedirectedOutput redirected(&refusing);
    code = cplan::cli::main_entry(3, arguments);
  }
  CPLAN_CHECK_EQ(code, 4);
}

// --out replaces its destination. It replaced the request document, and the prior
// plan although persisted plans are immutable.
CPLAN_TEST(contract, the_destination_is_none_of_the_documents_that_are_read) {
  const Scratch scratch("destination");
  const std::string request = scratch.file("request.json");
  const std::vector<std::byte> original = read_file_bytes(request_path());
  write_file_bytes(request, original);
  const CommandResult planned = run({"plan", "--input", request, "--out", request});
  CPLAN_CHECK(planned.code == ExitCode::usage);
  CPLAN_CHECK(read_file_bytes(request) == original);

  const std::string prior = planned_artifact(scratch);
  const std::string same_file = scratch.path() + "/./prior.cplan";
  const CommandResult replanned =
      run({"replan", "--plan", prior, "--observed", data_path("observed-partial.json"), "--input",
           request, "--out", same_file});
  CPLAN_CHECK(replanned.code == ExitCode::usage);
  const auto kept = cplan::read_plan_artifact(prior);
  CPLAN_REQUIRE_OK(kept);
  CPLAN_CHECK_EQ(kept.value().plan.generation.value(), 1u);

  // Another destination is replaced as documented.
  const std::string next = scratch.file("next.cplan");
  for (int round = 0; round < 2; ++round) {
    CPLAN_CHECK(run({"replan", "--plan", prior, "--observed", data_path("observed-partial.json"),
                     "--input", request, "--out", next})
                    .code == ExitCode::success);
  }
}

// "wrote artifact" and artifactPath were printed for a file that was never written.
CPLAN_TEST(contract, only_a_written_artifact_is_announced) {
  const Scratch scratch("announce");
  const std::string artifact = scratch.file("absent/plan.cplan");
  const CommandResult text = run({"plan", "--input", request_path(), "--out", artifact});
  CPLAN_CHECK(text.code == ExitCode::io_error);
  CPLAN_CHECK(text.output.find("wrote artifact") == std::string::npos);
  CPLAN_CHECK(!text.error.empty());
  const CommandResult json = run({"plan", "--input", request_path(), "--out", artifact}, true);
  CPLAN_CHECK(json.code == ExitCode::io_error);
  CPLAN_CHECK(json.output.find("artifactPath") == std::string::npos);
}

// CLI.md: `deps --step` prints the same document as `explain`, and an invalid
// identity is exit code 3. deps looked for the step '' and reported exit code 4.
CPLAN_TEST(contract, deps_and_explain_treat_a_step_alike) {
  const Scratch scratch("deps");
  const std::string prior = planned_artifact(scratch);
  for (const char* step : {"not a step", "step-absent", "step-4f88082fd1d7e6a92d2b69d2"}) {
    const CommandResult explained = run({"explain", "--plan", prior, "--step", step}, true);
    const CommandResult listed = run({"deps", "--plan", prior, "--step", step}, true);
    CPLAN_CHECK(explained.code == listed.code);
    CPLAN_CHECK_EQ(explained.error, listed.error);
    CPLAN_CHECK_EQ(explained.output, listed.output);
  }
}
