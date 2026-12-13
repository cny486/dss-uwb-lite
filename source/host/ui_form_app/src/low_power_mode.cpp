#include "low_power_mode.h"

#include <QCheckBox>
#include <QSet>
#include <QStringList>
#include "qcustomplot.h"

namespace {
constexpr int kLowPowerDeviceLimit = 3;

bool is_online_or_no_filter(const QStringList& onlineIps, const QString& ip)
{
  return onlineIps.isEmpty() || onlineIps.contains(ip);
}

QStringList selected_low_power_ips(QCustomPlot* plot)
{
  if (!plot) return {};

  const QStringList configuredIps = plot->property("low_power_selected_ips").toStringList();
  if (configuredIps.isEmpty()) return {};

  QStringList selectedIps;
  QSet<QString> seenIps;
  for (const QString& rawIp : configuredIps) {
    const QString ip = rawIp.trimmed();
    if (ip.isEmpty() || seenIps.contains(ip)) continue;
    seenIps.insert(ip);
    selectedIps.push_back(ip);
    if (selectedIps.size() >= kLowPowerDeviceLimit) break;
  }
  return selectedIps;
}
}

bool is_low_power_mode_enabled(QCustomPlot* plot)
{
  if (!plot || !plot->window()) return false;
  if (auto* chk = plot->window()->findChild<QCheckBox*>(QStringLiteral("low_power_mode"))) {
    return chk->isChecked();
  }
  return false;
}

std::vector<std::string> select_wave_devices_by_power_mode(
  QCustomPlot* plot,
  const std::map<std::string, std::vector<WaveFrameLight>>& allDeviceData,
  const QStringList& onlineIps
)
{
  std::vector<std::string> filtered;
  filtered.reserve(allDeviceData.size());

  for (const auto& kv : allDeviceData) {
    const QString ip = QString::fromStdString(kv.first);
    if (is_online_or_no_filter(onlineIps, ip)) {
      filtered.push_back(kv.first);
    }
  }

  if (filtered.empty() || !is_low_power_mode_enabled(plot)) {
    return filtered;
  }

  if (plot) {
    std::vector<std::string> selected;
    selected.reserve(std::min<int>(kLowPowerDeviceLimit, static_cast<int>(filtered.size())));
    QSet<QString> appendedIps;

    const QStringList configuredIps = selected_low_power_ips(plot);
    for (const QString& configuredIp : configuredIps) {
      for (const auto& ip : filtered) {
        const QString candidateIp = QString::fromStdString(ip);
        if (configuredIp == candidateIp && !appendedIps.contains(candidateIp)) {
          selected.push_back(ip);
          appendedIps.insert(candidateIp);
          break;
        }
      }
    }

    const QString latestIp = plot->property("latest_wave_ip").toString();
    if (!latestIp.isEmpty() && selected.size() < static_cast<size_t>(kLowPowerDeviceLimit)) {
      for (const auto& ip : filtered) {
        const QString candidateIp = QString::fromStdString(ip);
        if (latestIp == candidateIp && !appendedIps.contains(candidateIp)) {
          plot->setProperty("low_power_target_ip", latestIp);
          selected.push_back(ip);
          appendedIps.insert(candidateIp);
          break;
        }
      }
    }

    for (const auto& ip : filtered) {
      const QString candidateIp = QString::fromStdString(ip);
      if (appendedIps.contains(candidateIp)) continue;
      if (selected.size() >= static_cast<size_t>(kLowPowerDeviceLimit)) break;
      selected.push_back(ip);
      appendedIps.insert(candidateIp);
    }

    if (!selected.empty()) {
      plot->setProperty("low_power_target_ip", QString::fromStdString(selected.front()));
      return selected;
    }

    plot->setProperty("low_power_target_ip", QString::fromStdString(filtered.front()));
  }

  return filtered;
}
