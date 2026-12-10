// SPDX-FileCopyrightText: 2020 Henri Chain <henri.chain@enioka.com>
// SPDX-FileCopyrightText: 2026 Elia Chiesa <e.chiesa73@gmail.com>
//
// SPDX-License-Identifier: LGPL-2.1-or-later

#ifndef FOREGROUNDBOOSTER_H
#define FOREGROUNDBOOSTER_H
#include "boostersettings.h"
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <tasksmodel.h>
#include <KApplicationScope>

class KApplicationScope;

class ForegroundBooster : public QObject
{
public:
    ForegroundBooster(QObject *parent = nullptr);
    ~ForegroundBooster();

public Q_SLOTS:
    void onActiveWindowChanged();
    void onWindowRemoved(const QModelIndex &parent, int first, int last);

private:
    TaskManager::TasksModel *m_tasksModel;

    BoosterSettings *m_settings;
    uint m_currentPid;
    QString m_currentAppid;
    QHash<uint, KApplicationScope *> m_appsByPid;

   // Writes the guard into the unit's cgroup and into every intermediate slice
   // below app.slice, so the effective protection is not capped at 0.
   void applyDeviceMemoryLow(KApplicationScope *app, const CGroupDeviceMemoryLimitList &limits);
   bool writeGuardChain(KApplicationScope *app, const CGroupDeviceMemoryLimitList &limits);
   void retryDeviceMemoryLow();

   QPointer<KApplicationScope> m_retryApp;
   CGroupDeviceMemoryLimitList m_retryLimits;
   int m_retryAttempt = 0;
   QTimer m_retryTimer;
   QSet<QString> m_guardedSlices;

   CGroupDeviceMemoryLimitList m_boostedGPUMemoryLimit;
   CGroupDeviceMemoryLimitList m_nonBoostedGPUMemoryLimit;
};

#endif // FOREGROUNDBOOSTER_H
