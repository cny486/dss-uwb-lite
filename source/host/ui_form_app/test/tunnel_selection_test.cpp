#include "../src/TunnelSelection.h"
#include <cstdio>
#include <cstdlib>

namespace {
struct Device {
  QString uuid6;
  tunnel_selection::Reference ref;
};

void check(bool passed, const char* message)
{
  if (passed) return;
  std::fprintf(stderr, "Failed: %s\n", message);
  std::exit(EXIT_FAILURE);
}

QString select(QVector<Device>& devices, const QPointF* previous = nullptr)
{
  const auto latest = tunnel_selection::sortLocal(
      devices, [](const Device& d) { return d.ref; }, previous);
  tunnel_selection::improveGeometry(devices, [](const Device& d) { return d.ref.position; });
  return latest;
}

void testBend()
{
  using tunnel_selection::useLocalReferences;
  check(useLocalReferences("bend", false, false), "bend");
  check(useLocalReferences("entrance", false, true) &&
        useLocalReferences("entrance", true, false), "incomplete entrance");
  check(!useLocalReferences("entrance", true, true) &&
        !useLocalReferences("manual", false, false), "straight section retains heading");

  // 2026-12-15 15:54:56, rounded network results. Global Y would leave
  // out 711 even though it is the closest neighbor of 712.
  QVector<Device> devices{
    {"000712", {{-3.03, 9.11}, 10, true}}, {"000706", {{0.03, 8.39}, 10, true}},
    {"000709", {{0.25, 10.26}, 10, true}}, {"000707", {{1.97, 8.90}, 10, true}},
    {"000710", {{-1.66, 9.83}, 10, true}}, {"000711", {{-1.85, 8.43}, 10, true}},
    {"000708", {{1.92, 10.15}, 10, true}}, {"000799", {{0, 0}, 20, false}}
  };
  check(select(devices) == "000712", "same-batch UUID ordering");
  check(devices[0].uuid6 == "000712" && devices[1].uuid6 == "000711" &&
        devices[2].uuid6 == "000710" && devices[3].uuid6 == "000706",
        "post-turn neighborhood");
  std::puts("Bend replay selected 712, 711, 710, 706.");

  devices[2].ref.fixedAtMs = 11;
  check(select(devices) == "000710" && devices.first().uuid6 == "000710",
        "independent confirmation takes precedence over UUID");
  const auto lookup=[](const Device& d){return d.ref;};
  check(tunnel_selection::sortLocal(devices,lookup,nullptr,"000713")=="000712" &&
        devices.first().uuid6=="000712","late lower UUID confirmation cannot redirect front");
  check(tunnel_selection::sortLocal(devices,lookup,nullptr,"000709")=="000708",
        "backfill uses neighboring UUID, regardless of confirmation time");
  const QPointF previous(1.90, 10.0);
  check(select(devices, &previous).isEmpty() && devices.first().uuid6 == "000708",
        "relocation uses previous position");
}

void testGeometry()
{
  QVector<Device> devices{
    {"000001", {{0, 0}, 5, true}}, {"000002", {{0, 1}, 4, true}},
    {"000003", {{0, 2}, 3, true}}, {"000004", {{0, 3}, 2, true}},
    {"000005", {{4, 0}, 1, true}}
  };
  check(select(devices) == "000001" && devices[3].uuid6 == "000005",
        "replace fourth collinear reference");
  devices = {{"000001", {{0, 0}, 0, false}}, {"000002", {{-3, 1}, 0, false}},
             {"000003", {{3, 1}, 0, false}}};
  check(select(devices).isEmpty() && devices.size() == 3 && devices.first().uuid6 == "000001",
        "no advancing station yet");
  devices.clear();
  check(select(devices).isEmpty() && devices.isEmpty(), "no available references");
}
} // namespace

int main()
{
  testBend();
  testGeometry();
  std::puts("Tunnel selection tests passed.");
  return EXIT_SUCCESS;
}
