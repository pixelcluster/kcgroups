// SPDX-FileCopyrightText: 2020 Henri Chain <henri.chain@enioka.com>
// SPDX-FileCopyrightText: 2026 Elia Chiesa <e.chiesa73@gmail.com>
//
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "foregroundbooster.h"
#include <QtCore>
#include <abstracttasksmodel.h>
#include <algorithm>
#include <fstream>

using namespace TaskManager;

namespace {
// A cgroup only gets a dmem.low file once the dmem controller is enabled in its
// parent's cgroup.subtree_control. app.slice has it, but a freshly created
// app-<id>.slice starts empty and dmemcg-booster enables it a second or so
// later -- long enough for a game's first window to be focused already.
void enableDmemController(const QString &cgroupDir)
{
    QFile file(cgroupDir + QStringLiteral("/cgroup.subtree_control"));
    if (!file.open(QIODevice::WriteOnly)) {
        return; // not ours to enable: leave it to whoever owns it
    }
    file.write(QByteArrayLiteral("+dmem"));
}

// Write one dmem.low guard (a line per GPU region) into a single cgroup.
bool writeDmemLow(const QString &cgroupDir, const CGroupDeviceMemoryLimitList &limits)
{
    if (cgroupDir.isEmpty()) {
        return false;
    }

    const auto slash = cgroupDir.lastIndexOf(QLatin1Char('/'));
    if (slash > 0) {
        enableDmemController(cgroupDir.left(slash));
    }

    QFile file(cgroupDir + QStringLiteral("/dmem.low"));
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        qWarning() << "Cannot open" << file.fileName() << "for writing";
        return false;
    }

    QByteArray contents;
    for (const auto &limit : limits) {
        contents += limit.path.toUtf8() + ' ' + QByteArray::number(limit.limit) + '\n';
    }

    const qint64 written = file.write(contents);
    if (written != contents.size()) {
        qWarning() << "Short write to" << file.fileName();
        return false;
    }
    return true;
}

// dmem.low is best-effort protection and it is hierarchical: the effective
// protection of a leaf is capped by the dmem.low of every ancestor, so a leaf
// guard alone protects nothing when VRAM reclaim is app-vs-app. Return the
// unit's own cgroup followed by every intermediate slice between it and
// app.slice. KDE and Steam nest apps in app-<something>.slice
// (app-com.microsoft.VSCodeInsiders.slice, app-2163324753.slice for a Steam
// game), and that intermediate slice is the level nothing fills.
QStringList guardedCgroups(const QString &cgroup)
{
    QStringList cgroups;
    if (cgroup.isEmpty()) {
        return cgroups;
    }
    cgroups.append(cgroup);

    static const QString appSlice = QStringLiteral("/app.slice/");
    const auto boundary = cgroup.lastIndexOf(appSlice);
    if (boundary < 0) {
        return cgroups; // not under app.slice: only the unit itself
    }

    QString dir = cgroup.left(boundary + appSlice.size()); // ends with '/'
    const auto parts = cgroup.mid(boundary + appSlice.size()).split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (int i = 0; i + 1 < parts.size(); ++i) { // the last part is the unit itself
        dir += parts.at(i);
        cgroups.append(dir);
        dir += QLatin1Char('/');
    }
    return cgroups;
}
} // namespace

ForegroundBooster::ForegroundBooster(QObject *parent)
    : QObject(parent)
    , m_tasksModel(new TasksModel(this))
    , m_settings(new BoosterSettings(this))

{
   connect(m_tasksModel, &TasksModel::activeTaskChanged, this, &ForegroundBooster::onActiveWindowChanged);
   connect(m_tasksModel, &TasksModel::activeTaskChanged, this, &ForegroundBooster::onActiveWindowChanged);
   connect(m_tasksModel,
           &TasksModel::dataChanged,
           [this](const QModelIndex &topLeft, const QModelIndex &bottomRight, const QList<int> &roles) {
               Q_UNUSED(topLeft)
               Q_UNUSED(bottomRight)
               if (roles.contains(AbstractTasksModel::IsWindow) || roles.isEmpty()) {
                   onActiveWindowChanged();
               }
           });
   connect(m_tasksModel, &TasksModel::activityChanged, this, &ForegroundBooster::onActiveWindowChanged);
   connect(m_tasksModel, &TasksModel::virtualDesktopChanged, this, &ForegroundBooster::onActiveWindowChanged);
   connect(m_tasksModel, &TasksModel::countChanged, this, &ForegroundBooster::onActiveWindowChanged);
   connect(m_tasksModel, &TasksModel::rowsAboutToBeRemoved, this, &ForegroundBooster::onWindowRemoved);

   m_retryTimer.setSingleShot(true);
   m_retryTimer.setInterval(300);
   connect(&m_retryTimer, &QTimer::timeout, this, &ForegroundBooster::retryDeviceMemoryLow);

    CGroupDeviceMemoryLimit limit;

    std::ifstream capacityStream = std::ifstream("/sys/fs/cgroup/dmem.capacity");
    if (capacityStream.is_open()) {
       for (std::string line; std::getline(capacityStream, line); ) {
          auto spacePos = line.find(' ');
          if (spacePos == std::string::npos)
             continue;
          const auto device = line.substr(0, spacePos);
          limit.path = QString::fromStdString(device);

          const unsigned long value = std::stoul(line.substr(spacePos + 1, line.size()));

          limit.limit = value;
          m_boostedGPUMemoryLimit.push_back(limit);
          limit.limit = 0;
          m_nonBoostedGPUMemoryLimit.push_back(limit);
       }
    }
}

ForegroundBooster::~ForegroundBooster()
{
}

// The library writes dmem.low into the unit's own cgroup only. Write it into the
// unit's ancestors below app.slice too, otherwise an app nested in
// app-<something>.slice (Steam games, VS Code, Chromium) has its guard capped at
// 0 by that slice -- protection that does not exist for app-vs-app reclaim.
void ForegroundBooster::applyDeviceMemoryLow(KApplicationScope *app, const CGroupDeviceMemoryLimitList &limits)
{
    if (app == nullptr) {
        return;
    }

    m_retryTimer.stop();
    m_retryApp = nullptr;
    m_retryAttempt = 0;

    if (writeGuardChain(app, limits)) {
        return;
    }

    // The guard could not be written yet (a brand new cgroup whose dmem files
    // are still materialising); try again shortly instead of leaving the focused
    // app unprotected until the next focus change.
    m_retryApp = app;
    m_retryLimits = limits;
    m_retryTimer.start();
}

bool ForegroundBooster::writeGuardChain(KApplicationScope *app, const CGroupDeviceMemoryLimitList &limits)
{
    const QStringList cgroups = guardedCgroups(app->cgroup());
    if (cgroups.isEmpty()) {
        qDebug() << "No cgroup known for" << app->id() << "yet, skipping the dmem.low guard";
        return false;
    }

    qDebug() << "Applying dmem.low to" << app->id() << "and" << cgroups.size() - 1 << "ancestor slice(s)";
    bool ok = true;
    for (const auto &cgroup : cgroups) {
        ok = writeDmemLow(cgroup, limits) && ok;
    }

    // An app-<id>.slice outlives the app; drop the guard left on a slice that is
    // no longer on the focused app's chain, or it keeps protecting a whole
    // background subtree.
    const QSet<QString> slices(cgroups.constBegin() + 1, cgroups.constEnd());
    for (const auto &slice : std::as_const(m_guardedSlices)) {
        if (!slices.contains(slice)) {
            writeDmemLow(slice, m_nonBoostedGPUMemoryLimit);
        }
    }
    m_guardedSlices = slices;

    return ok;
}

void ForegroundBooster::retryDeviceMemoryLow()
{
    if (m_retryApp.isNull()) {
        return;
    }
    if (++m_retryAttempt > 10) {
        qWarning() << "Giving up on the dmem.low guard for" << m_retryApp->id() << "after" << m_retryAttempt - 1
                   << "retries";
        m_retryApp = nullptr;
        return;
    }
    if (writeGuardChain(m_retryApp, m_retryLimits)) {
        m_retryApp = nullptr;
        return;
    }
    m_retryTimer.start();
}

void ForegroundBooster::onWindowRemoved(const QModelIndex &parent, int first, int last)
{
    for (int row = first; row <= last; row++) {
        const auto index = m_tasksModel->index(row, 0, parent);
        const auto pid = m_tasksModel->data(index, AbstractTasksModel::AppPid).toUInt();

        if (m_appsByPid.contains(pid)) {
            const auto app = m_appsByPid.value(pid);
            if (app) {
                qDebug() << "Removing" << app->id() << "from cache";
            }
            delete app;
            m_appsByPid.remove(pid);
        }
    }
}

void ForegroundBooster::onActiveWindowChanged()
{
    qDebug() << "Checking active tasks";
    auto activeTaskIndex = m_tasksModel->activeTask();
    if (!m_tasksModel->data(activeTaskIndex, AbstractTasksModel::IsWindow)
             .toBool()) {
       activeTaskIndex = {};
       for (int i = 0; i < m_tasksModel->rowCount(); ++i) {
          const QModelIndex &idx = m_tasksModel->makeModelIndex(i);

          if (idx.data(AbstractTasksModel::IsActive).toBool()) {
             if (idx.data(AbstractTasksModel::IsWindow).toBool()) {
                activeTaskIndex = idx;
                break;
             } else {
                const auto pid = m_tasksModel->data(idx, AbstractTasksModel::AppPid).toUInt();
                qDebug() << "No window detected, checking group children: " << pid;
             }
             if (m_tasksModel->groupMode() != TasksModel::GroupDisabled
                 && m_tasksModel->rowCount(idx)) {
                for (int j = 0; j < m_tasksModel->rowCount(idx); ++j) {
                   const QModelIndex &child
                       = m_tasksModel->makeModelIndex(i, j);

                   if (child.data(AbstractTasksModel::IsWindow).toBool()) {
                      activeTaskIndex = child;
                      break;
                   }
                }
                if (activeTaskIndex != QModelIndex{}) {
                   break;
                }
             }
          }
       }
    }

    if (activeTaskIndex == QModelIndex{}) {
       qDebug() << "No active task found";
       return;
    }

    const auto appid = m_tasksModel->data(activeTaskIndex, AbstractTasksModel::AppId).toString();
    const auto pid = m_tasksModel->data(activeTaskIndex, AbstractTasksModel::AppPid).toUInt();
    const auto isWindow = m_tasksModel->data(activeTaskIndex, AbstractTasksModel::IsWindow).toBool();

    if (!isWindow) {
        qDebug() << "NOT WINDOW" << pid;

        return;
    }

    if (pid == m_currentPid) {
        qDebug() << "SAME PID" << appid;
        return;
    }

    const auto prevApp = m_appsByPid.value(m_currentPid);
    qDebug() << "Switching from" << m_currentAppid << "to" << appid;

    KApplicationScope *currentApp;

    if (m_appsByPid.contains(pid)) {
        currentApp = m_appsByPid[pid];
        if (currentApp == nullptr) {
            qDebug() << "Previous unmanaged app focused: appid =" << appid << ", pid =" << pid;
        } else {
            qDebug() << "Previous  systemd  app focused:" << currentApp->id() << ", appid =" << appid << ", pid =" << pid;
        }
    } else {
        qDebug() << "New window focused: appid =" << appid << ", pid =" << pid;
        currentApp = KApplicationScope::fromPid(pid, this);
        m_appsByPid[pid] = currentApp;
        if (currentApp == nullptr) {
            qDebug() << "This new window is not managed by systemd";
        }
    }

    if (prevApp != currentApp) {
        if (prevApp != nullptr) {
            qDebug() << "resetting" << prevApp->id() << "weight to default";
            prevApp->setCpuWeight(OptionalQULongLong());
            applyDeviceMemoryLow(prevApp, m_nonBoostedGPUMemoryLimit);
        }
        if (currentApp != nullptr) {
            qDebug() << "setting" << currentApp->id() << "weight to" << (float)m_settings->boostedCpuWeight() / 100.
                    << "times normal weight";
            currentApp->setCpuWeight(m_settings->boostedCpuWeight());
            applyDeviceMemoryLow(currentApp, m_boostedGPUMemoryLimit);
        }
    } else {
        qDebug() << "Changed to different window of same app";
    }
    m_currentPid = pid;
    m_currentAppid = appid;
}
