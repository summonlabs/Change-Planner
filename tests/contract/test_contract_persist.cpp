#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX  // windows.h min/max macros must not leak into the standard library
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "change_planner/core/utf8.hpp"
#include "change_planner/persist/artifact.hpp"
#include "tests/support/fixtures.hpp"
#include "tests/support/test_framework.hpp"

using namespace cplan_test;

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
  const std::string& path() const { return path_; }

 private:
  std::string path_;
};

cplan::Plan capacity_plan() {
  Scenario scenario = make_ladder(TopologyOptions{});
  for (cplan::DesiredLink& link : scenario.target.links) {
    link.spec.capacity = cplan::CapacityUnits(link.spec.capacity.value() + 2500);
  }
  refresh_request(scenario);
  const cplan::PlanResult result = run_plan(scenario);
  CPLAN_REQUIRE(result.ok());
  return result.plan();
}

std::size_t file_count(const std::string& directory) {
  std::size_t count = 0;
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    static_cast<void>(entry);
    ++count;
  }
  return count;
}

}  // namespace

// The writer reported success for artifacts no reader accepts: a text above the
// bound of the reader, or text that is not UTF-8.
CPLAN_TEST(contract, only_a_readable_artifact_is_published) {
  const Scratch scratch("unreadable");
  const cplan::Plan plan = capacity_plan();
  const std::string path = scratch.path() + "/plan.cplan";

  cplan::Plan oversized = plan;
  oversized.label = std::string(std::size_t{1024} * 1024 + 1, 'x');
  CPLAN_CHECK_ERROR(cplan::write_plan_artifact(path, oversized), cplan::ErrorCode::size_limit);
  cplan::Plan foreign = plan;
  foreign.label = "\xC4nderung";
  CPLAN_CHECK_ERROR(cplan::write_plan_artifact(path, foreign), cplan::ErrorCode::malformed_input);
  CPLAN_CHECK_EQ(file_count(scratch.path()), std::size_t{0});

  // An artifact that is already there survives the refused one.
  CPLAN_REQUIRE_OK(cplan::write_plan_artifact(path, plan));
  CPLAN_CHECK(!cplan::write_plan_artifact(path, foreign).ok());
  const auto kept = cplan::read_plan_artifact(path);
  CPLAN_REQUIRE_OK(kept);
  CPLAN_CHECK(kept.value().plan == plan);

  // The longest text the reader accepts is still written.
  cplan::Plan longest = plan;
  longest.label = std::string(std::size_t{1024} * 1024, 'x');
  CPLAN_CHECK_OK(cplan::write_plan_artifact(path, longest));
  CPLAN_CHECK_OK(cplan::read_plan_artifact(path));
  CPLAN_CHECK_EQ(file_count(scratch.path()), std::size_t{1});
}

// Control: passes on the released code as well.
CPLAN_TEST(contract, a_failed_publication_leaves_nothing_behind) {
  const Scratch scratch("failed");
  const std::string destination = scratch.path() + "/occupied";
  std::filesystem::create_directories(destination + "/kept");
  CPLAN_CHECK(!cplan::write_plan_artifact(destination, capacity_plan()).ok());
  CPLAN_CHECK_EQ(file_count(scratch.path()), std::size_t{1});
  CPLAN_CHECK(std::filesystem::is_directory(destination + "/kept"));
}

#if defined(_WIN32)
// A directory that cannot be listed was reported as a clean scan of no artifacts.
CPLAN_TEST(contract, a_directory_that_cannot_be_read_is_not_empty) {
  const Scratch scratch("locked");
  CPLAN_REQUIRE_OK(cplan::write_plan_artifact(scratch.path() + "/plan.cplan", capacity_plan()));
  // Whoever holds a directory without sharing keeps everybody else from listing it.
  const HANDLE held =
      CreateFileW(std::filesystem::path(scratch.path()).c_str(), GENERIC_READ, 0, nullptr,
                  OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  CPLAN_REQUIRE(held != INVALID_HANDLE_VALUE);
  const auto scan = cplan::scan_plan_directory(scratch.path());
  CloseHandle(held);
  CPLAN_CHECK_ERROR(scan, cplan::ErrorCode::not_found);
}

// One file whose name the code page cannot express ended the scan with an
// exception, so the artifacts beside it were not reported either.
CPLAN_TEST(contract, a_name_outside_the_code_page_is_reported) {
  const Scratch scratch("names");
  const std::filesystem::path directory(scratch.path());
  const std::string plain = scratch.path() + "/plain.cplan";
  CPLAN_REQUIRE_OK(cplan::write_plan_artifact(plain, capacity_plan()));
  const std::vector<std::byte> bytes = read_file_bytes(plain);
  {
    std::ofstream stream(directory / L"\u65E5\u672C.cplan", std::ios::binary);
    stream.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    CPLAN_REQUIRE(stream.good());
  }
  {
    std::wstring half = L"half-";
    half.push_back(static_cast<wchar_t>(0xD800));
    half += L".cplan.partial-1-0";
    std::ofstream stream(directory / half, std::ios::binary);
    stream << "cut";
    CPLAN_REQUIRE(stream.good());
  }
  const auto scan = cplan::scan_plan_directory(scratch.path());
  CPLAN_REQUIRE_OK(scan);
  CPLAN_CHECK_EQ(scan.value().readable_count, std::size_t{2});
  CPLAN_CHECK_EQ(scan.value().unreadable_count, std::size_t{1});
  bool named = false;
  for (const cplan::ArtifactScanEntry& entry : scan.value().entries) {
    named = named || entry.path.find("\xE6\x97\xA5\xE6\x9C\xAC.cplan") != std::string::npos;
    if (!entry.readable) {
      CPLAN_CHECK(entry.error.find("incomplete publication") != std::string::npos);
    }
  }
  CPLAN_CHECK(named);
}
#endif
