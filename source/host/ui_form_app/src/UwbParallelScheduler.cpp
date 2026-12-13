#include "AppWindow.h"

namespace {

constexpr int kPreferredParallelGroupSize = 3;

int pairCountForDeviceCount(int deviceCount) {
  return deviceCount < 2 ? 0 : (deviceCount * (deviceCount - 1)) / 2;
}

QVector<QPair<int, int>> buildChannelPairs(const QVector<int>& deviceIndices) {
  QVector<QPair<int, int>> pairs;
  for (int senderOffset = 0; senderOffset < deviceIndices.size(); ++senderOffset) {
    for (int targetOffset = senderOffset + 1; targetOffset < deviceIndices.size(); ++targetOffset) {
      pairs.push_back(qMakePair(deviceIndices[senderOffset], deviceIndices[targetOffset]));
    }
  }
  return pairs;
}

int chooseEffectiveParallelGroupCount(int deviceCount, int maxChannelCount) {
  if (deviceCount < 2 || maxChannelCount <= 0) return 0;

  const int maxGroupCount = std::max(1, std::min(maxChannelCount, deviceCount / 2));
  int bestGroupCount = 1;
  int bestSizePenalty = std::numeric_limits<int>::max();
  int bestRoundCount = std::numeric_limits<int>::max();
  int bestPairCount = -1;

  for (int groupCount = 1; groupCount <= maxGroupCount; ++groupCount) {
    const int baseGroupSize = deviceCount / groupCount;
    const int remainder = deviceCount % groupCount;
    const int largestGroupSize = baseGroupSize + (remainder > 0 ? 1 : 0);
    const int smallestGroupSize = baseGroupSize;
    if (smallestGroupSize < 2) continue;

    const int sizePenalty = std::abs(largestGroupSize - kPreferredParallelGroupSize)
      + std::abs(smallestGroupSize - kPreferredParallelGroupSize);
    const int roundCount = pairCountForDeviceCount(largestGroupSize);
    const int totalPairCount = remainder * pairCountForDeviceCount(largestGroupSize)
      + (groupCount - remainder) * pairCountForDeviceCount(smallestGroupSize);

    const bool betterCandidate = sizePenalty < bestSizePenalty
      || (sizePenalty == bestSizePenalty && roundCount < bestRoundCount)
      || (sizePenalty == bestSizePenalty && roundCount == bestRoundCount && totalPairCount > bestPairCount)
      || (sizePenalty == bestSizePenalty && roundCount == bestRoundCount && totalPairCount == bestPairCount && groupCount < bestGroupCount);
    if (!betterCandidate) continue;

    bestGroupCount = groupCount;
    bestSizePenalty = sizePenalty;
    bestRoundCount = roundCount;
    bestPairCount = totalPairCount;
  }

  return bestGroupCount;
}

}

QVector<AppWindow::AutoUwbScheduleItem> AppWindow::buildParallelAutoUwbSchedule(const QVector<UwbDeviceEntry>& devices,
                                                                                 int channelCount) const {
  QVector<AutoUwbScheduleItem> schedule;
  if (devices.size() < 2 || channelCount <= 0) return schedule;

  QSet<QString> stationUuidSet;
  for (const QString& rawStationUuid : effectiveKnownBaseStationUuids()) {
    const QString stationUuid = normalizeUuid6(rawStationUuid);
    if (stationUuid.size() == 6) stationUuidSet.insert(stationUuid);
  }

  QVector<int> nonStationIndices;
  nonStationIndices.reserve(devices.size());
  for (int index = 0; index < devices.size(); ++index) {
    const QString deviceUuid = normalizeUuid6(devices[index].uuid6);
    if (stationUuidSet.contains(deviceUuid)) continue;
    nonStationIndices.push_back(index);
  }

  if (nonStationIndices.size() < 2) return schedule;

  const int effectiveChannelCount = chooseEffectiveParallelGroupCount(static_cast<int>(nonStationIndices.size()), channelCount);
  QVector<QVector<int>> channelGroups(effectiveChannelCount);
  const int baseGroupSize = nonStationIndices.size() / effectiveChannelCount;
  const int remainder = nonStationIndices.size() % effectiveChannelCount;

  int nextDeviceOffset = 0;
  for (int channelIndex = 0; channelIndex < effectiveChannelCount; ++channelIndex) {
    const int groupSize = baseGroupSize + (channelIndex < remainder ? 1 : 0);
    for (int groupOffset = 0; groupOffset < groupSize; ++groupOffset) {
      channelGroups[channelIndex].push_back(nonStationIndices[nextDeviceOffset++]);
    }
  }

  QVector<QVector<QPair<int, int>>> channelPairs;
  channelPairs.reserve(channelGroups.size());
  int maxRoundCount = 0;
  for (const auto& channelGroup : channelGroups) {
    QVector<QPair<int, int>> pairs = buildChannelPairs(channelGroup);
    maxRoundCount = std::max(maxRoundCount, static_cast<int>(pairs.size()));
    channelPairs.push_back(std::move(pairs));
  }

  for (int roundIndex = 0; roundIndex < maxRoundCount; ++roundIndex) {
    for (int channelIndex = 0; channelIndex < static_cast<int>(channelPairs.size()); ++channelIndex) {
      const auto& pairs = channelPairs[channelIndex];
      if (roundIndex >= pairs.size()) continue;

      AutoUwbScheduleItem item;
      item.round = roundIndex + 1;
      item.group = channelIndex + 1;
      item.senderIndex = pairs[roundIndex].first;
      item.targetIndex = pairs[roundIndex].second;
      item.measureChannel = static_cast<quint8>(channelIndex + 1);
      schedule.push_back(item);
    }
  }

  return schedule;
}