// SPDX-FileCopyrightText: 2021 - 2022 Uniontech Software Technology Co.,Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "dconfigrefmanager.h"
#include <QDebug>
#include <QEvent>

// 管理服务
class ServiceRef {
public:
    // 清除此资源的引用
    bool reset(const ConnKey &resource);

    // 服务是否还在占用资源
    bool release();
    // 服务key
    ConnServiceName service;
    // 同一服务下的所有资源
    QMap<ConnKey, ResourceRef*> resources;
};

// 管理资源， 资源及引用的个数
class ResourceRef {
public:
    // 资源是否还被使用
    bool release()
    {
        for (auto iter = services.begin(); iter != services.end(); iter++) {
            if (iter.value() > 0) {
                return false;
            }
        }
        return true;
    }
    // 增加服务引用计数
    void ref(ServiceRef* serviceRef)
    {
        services[serviceRef]++;
    }
    // 减少服务引用计数
    bool deref(ServiceRef* serviceRef)
    {
        if (--services[serviceRef] <= 0) {
            return reset(serviceRef);
        }
        return false;
    }

    // 清除此服务的引用情况
    bool reset(ServiceRef* serviceRef)
    {
        if (services.contains(serviceRef)) {
            services.remove(serviceRef);
            serviceRef->reset(resource);
        }
        return release();
    }

    int count(ServiceRef* serviceRef) {
        auto iter = services.find(serviceRef);
        if (iter != services.end()) {
            return iter.value();
        }
        return 0;
    }

    int count() {
        return std::accumulate(services.begin(), services.end(), 0);
    }

    // 资源key
    ConnKey resource;

    // 资源下所有服务对其的引用
    QMap<ServiceRef*, ConnRefCount> services;
};

bool ServiceRef::reset(const ConnKey &resource)
{
    if (resources.contains(resource)) {
        if (auto resourceRef = resources.take(resource)) {
            resourceRef->reset(this);
        }
    }
    return release();
}

bool ServiceRef::release()
{
    return resources.empty();
}

/*!
  class RefManager
 \brief 管理所有服务的资源引用情况
  同一个服务，同一个资源，多个引用
  同一个资源，不同服务，多个引用
  多个服务，多个资源，交叉引用
  服务断开，所有资源的同一资源的所有引用清除，
 */
RefManager::RefManager(QObject *parent)
    : QObject(parent),
      m_delayReleaseTime(30000) // 30s
{
}

RefManager::~RefManager()
{
    destroy();
}

/*!
 \brief 释放所有管理资源
 */
void RefManager::destroy()
{
    qDeleteAll(m_delayReleaseingConns);
    m_delayReleaseingConns.clear();
    m_idleSince.clear();
    qDeleteAll(services);
    services.clear();
    qDeleteAll(resources);
    resources.clear();
}

/*!
 \brief 增加资源的引用计数
 \a service 服务标识，对应连接进来的服务名称
 \a resource 资源标识，对应连接ID
 */
void RefManager::refResource(const ConnServiceName &service, const ConnKey &resource)
{
    cancelRelease(resource);
    auto serviceRef = getOrCreateService(service);
    auto resourceRef = getOrCreateResource(resource);

    serviceRef->resources[resource] = resourceRef;
    resourceRef->ref(serviceRef);
}

/*!
 \brief 减少资源的引用计数
 \a service 服务标识，对应连接进来的服务名称
 \a resource 资源标识，对应连接ID
 */
void RefManager::derefResource(const ConnServiceName &service, const ConnKey &resource)
{
    if (!services.contains(service)) {
        return;
    }
    auto serviceRef = services.value(service);

    if (!resources.contains(resource)) {
        return;
    }
    auto resourceRef = resources.value(resource);

    if (resourceRef->count(serviceRef) > 0 && resourceRef->deref(serviceRef)) {
        deleteResource({resourceRef});
    }
}

/*!
 \brief 服务释放导致的资源释放，清空此服务的所有资源引用
 \a service 服务标识，对应连接进来的服务名称
 */
void RefManager::releaseService(const ConnServiceName &service)
{
    if (!services.contains(service)) {
        return;
    }
    auto serviceRef = services.take(service);
    QList<ResourceRef*> deleteResources;
    // 清除此服务下的所有资源引用情况，若资源无服务占用，则删除资源
    auto serviceResourceRef = serviceRef->resources;
    for (auto resourceRef : serviceResourceRef) {

        if (resourceRef->reset(serviceRef)) {
            deleteResources.push_back(resourceRef);
        }
    }
    if (!deleteResources.empty()) {
        deleteResource(deleteResources);
    }

    delete serviceRef;
}

/*!
 \brief 设置资源延迟释放时间
 \a ms
 */
void RefManager::setDelayReleaseTime(const int ms)
{
    m_delayReleaseTime = ms;

    const int TimeOut = 1; // min
    if (ms > (TimeOut * 1000 * 60)) {
        qCWarning(cfLog, "It maybe consume resources too much when delayReleaseTime too long , recommand less %d min.", TimeOut);
    }

    for (auto it = m_delayReleaseingConns.cbegin(); it != m_delayReleaseingConns.cend(); ++it) {
        const auto elapsed = m_idleSince.value(it.key()).elapsed();
        it.value()->start(int(qMax<qint64>(0, ms - elapsed)));
    }
}

void RefManager::cancelRelease(const ConnKey &key)
{
    if (auto timer = m_delayReleaseingConns.take(key)) {
        timer->stop();
        timer->deleteLater();
        m_idleSince.remove(key);
    }
}

void RefManager::discardUser(uint uid)
{
    for (const auto &key : resources.keys()) {
        if (getConnectionKey(key) != uid)
            continue;
        cancelRelease(key);
        auto ref = resources.take(key);
        for (auto service : ref->services.keys())
            ref->reset(service);
        // Normal release would save the user's cache again.
        delete ref;
    }
}

/*!
 \brief 资源延迟释放时间
 \return
 */
int RefManager::delayReleaseTime() const
{
    return m_delayReleaseTime;
}

/*!
  \internal
 \brief 获得所有服务对指定资源的引用数量之和
 */
int RefManager::getRefResourceCountOnAllService(const ConnKey &resource)
{
    auto iter = resources.find(resource);
    if (iter == resources.end()) {
        return 0;
    }
    return iter.value()->count();
}

/*!
  \internal
 \brief 获得指定服务对所有资源的引用数量之和
 */
int RefManager::getRefResourceCountOnTheService(const ConnServiceName &service)
{
    auto iter = services.find(service);
    if (iter == services.end()) {
        return 0;
    }
    const auto &serviceResourceRef = iter.value()->resources;
    return std::accumulate(serviceResourceRef.begin(), serviceResourceRef.end(), 0,
                    [iter](int init, ResourceRef *item){
        return init + item->count(iter.value());
    });
}

/*!
  \internal
 \brief 获得指定服务对所有资源的引用数量之和
 */
int RefManager::getServiceCountOnTheResource(const ConnKey &resource)
{
    auto iter = resources.find(resource);
    if (iter == resources.end()) {
        return 0;
    }
    return iter.value()->services.count();
}

/*!
  \internal
 \brief 获得指定服务对资源的引用数量
 */
int RefManager::getResourceCountOnTheService(const ConnServiceName &service)
{
    auto iter = services.find(service);
    if (iter == services.end()) {
        return 0;
    }
    return iter.value()->resources.count();
}

/*!
  \internal
 \brief 获得指定服务对指定资源的引用之和
 */
int RefManager::getRefResourceCountOnTheSR(const ConnServiceName &service, const ConnKey &resource)
{
    if (!services.contains(service)) {
        return 0;
    }
    auto serviceRef = services.value(service);

    if (!resources.contains(resource)) {
        return 0;
    }

    return resources.value(resource)->count(serviceRef);
}

/*!
  \internal
 \brief 获得服务数量
 */
int RefManager::getServiceCount()
{
    return services.count();
}

/*!
  \internal
 \brief 获得资源数量
 */
int RefManager::getResourceCount()
{
    return resources.count();
}

/*!
 \brief 获得资源,当资源不存在时,创建并初始化资源
 \a resource
 \return
 */
ResourceRef* RefManager::getOrCreateResource(const ConnKey &resource)
{
    auto iter = resources.find(resource);
    if (iter != resources.end()) {
        return *iter;
    }
    auto ref = new ResourceRef();
    ref->resource = resource;
    resources.insert(resource, ref);
    return ref;
}

/*!
 \brief 获得服务,当资源不存在时,创建并初始化服务
 \a service
 \return
 */
ServiceRef* RefManager::getOrCreateService(const ConnServiceName &service)
{
    auto iter = services.find(service);
    if (iter != services.end()) {
        return *iter;
    }
    auto ref = new ServiceRef();
    ref->service = service;
    services.insert(service, ref);
    return ref;
}

/*!
 \brief 删除资源
 \a deleteResources 需要删除的资源
 */
void RefManager::deleteResource(const QList<ResourceRef *> &deleteResources)
{
    if (m_delayReleaseTime <= 0) {
        doDeleteResource(deleteResources);
    } else {
        delayDeleteResource(deleteResources);
    }
}

/*!
 \brief 执行删除资源，真正删除资源
 \a deleteResources 需要删除的资源
 */
void RefManager::doDeleteResource(const QList<ResourceRef *> &deleteResources)
{
    QList<ServiceRef*> deleteServiceRefs;
    for (auto resourceRef : deleteResources) {
        // 清除此资源下的所有服务对引用情况，若服务没有引用任一资源，则删除服务
        for (auto serviceRef : resourceRef->services.keys()) {

            if (serviceRef->reset(resourceRef->resource)) {
                deleteServiceRefs.push_back(services.take(serviceRef->service));
            }
        }

        resources.remove(resourceRef->resource);
        emit releaseResource(resourceRef->resource);
    }
    qDeleteAll(deleteResources);
    qDeleteAll(deleteServiceRefs);
}

/*!
 \brief 延迟执行删除资源
 \a deleteResources 需要删除的资源
 */
void RefManager::delayDeleteResource(const QList<ResourceRef *> &deleteResources)
{
    for (auto resourceRef : deleteResources) {
        const ConnKey key = resourceRef->resource;
        auto timer = new QTimer(this);
        timer->setSingleShot(true);
        timer->setTimerType(Qt::PreciseTimer);
        connect(timer, &QTimer::timeout, this, [this, key, timer] {
            if (m_delayReleaseingConns.value(key) != timer)
                return;
            cancelRelease(key);
            auto ref = resources.value(key);
            if (ref && ref->release())
                doDeleteResource({ref});
        });
        m_delayReleaseingConns.insert(key, timer);
        m_idleSince[key].start();
        timer->start(m_delayReleaseTime);
    }
}

ConfigSyncRequestCache::ConfigSyncRequestCache(QObject *parent)
    : QObject(parent)
    , m_delaySyncTime(3000)
    , m_batchCount(20)
{
    m_clock.start();
}

ConfigSyncRequestCache::~ConfigSyncRequestCache() = default;

void ConfigSyncRequestCache::pushRequest(const ConfigCacheKey &key)
{
    schedule(key, m_delaySyncTime);
}

void ConfigSyncRequestCache::schedule(const ConfigCacheKey &key, int delay)
{
    if (m_configCacheKeys.contains(key))
        return;

    m_configCacheKeys.insert(key);
    const auto slot = qMakePair(m_clock.elapsed() + delay, ++m_sequence);
    m_schedule.insert(slot, key);
    if (m_schedule.firstKey() == slot)
        armTimer();
}

void ConfigSyncRequestCache::armTimer()
{
    m_syncTimer.stop();
    if (!m_schedule.isEmpty()) {
        const auto remaining = m_schedule.firstKey().first - m_clock.elapsed();
        m_syncTimer.start(int(qMax<qint64>(0, remaining)), Qt::PreciseTimer, this);
    }
}

void ConfigSyncRequestCache::retry(const ConfigCacheKey &key)
{
    if (m_configCacheKeys.contains(key))
        return;
    auto &attempt = m_failures[key];
    const qint64 delay = qint64(qMax(1, m_delaySyncTime)) << attempt;
    attempt = qMin(attempt + 1, 15);
    schedule(key, int(qMin<qint64>(30000, delay)));
}

void ConfigSyncRequestCache::complete(const ConfigCacheKey &key)
{
    // Explicit sync must not suppress an already scheduled subpath refresh.
    m_failures.remove(key);
}

void ConfigSyncRequestCache::discardUser(uint uid)
{
    for (auto it = m_schedule.begin(); it != m_schedule.end();) {
        const auto key = it.value();
        if (isUserKey(key) && getConnectionKey(getUserKey(key)) == uid) {
            m_configCacheKeys.remove(key);
            m_failures.remove(key);
            it = m_schedule.erase(it);
        } else {
            ++it;
        }
    }
    armTimer();
}

void ConfigSyncRequestCache::clear()
{
    m_syncTimer.stop();
    m_configCacheKeys.clear();
    m_schedule.clear();
    m_failures.clear();
}

static const QString ConfigSyncRequestCacheGlobalPrefix("g-");
static const QString ConfigSyncRequestCacheUserPrefix("u-");
ConfigCacheKey ConfigSyncRequestCache::globalKey(const ResourceKey &key)
{
    return QString("%1%2").arg(ConfigSyncRequestCacheGlobalPrefix).arg(key);
}

ConfigCacheKey ConfigSyncRequestCache::userKey(const ConnKey &key)
{
    return QString("%1%2").arg(ConfigSyncRequestCacheUserPrefix).arg(key);
}

bool ConfigSyncRequestCache::isGlobalKey(const ConfigCacheKey &key)
{
    return key.startsWith(ConfigSyncRequestCacheGlobalPrefix);
}

bool ConfigSyncRequestCache::isUserKey(const ConfigCacheKey &key)
{
    return key.startsWith(ConfigSyncRequestCacheUserPrefix);
}

ResourceKey ConfigSyncRequestCache::getGlobalKey(const ConfigCacheKey &key)
{
    return key.mid(ConfigSyncRequestCacheGlobalPrefix.size());
}

ConnKey ConfigSyncRequestCache::getUserKey(const ConfigCacheKey &key)
{
    return key.mid(ConfigSyncRequestCacheUserPrefix.size());
}

int ConfigSyncRequestCache::requestsCount() const
{
    return m_configCacheKeys.count();
}

int ConfigSyncRequestCache::delaySyncTime() const
{
    return m_delaySyncTime;
}

void ConfigSyncRequestCache::setDelaySyncTime(const int time)
{
    m_delaySyncTime = qMax(0, time);
}

int ConfigSyncRequestCache::batchCount() const
{
    return m_batchCount;
}

void ConfigSyncRequestCache::setBatchCount(const int count)
{
    m_batchCount = qMax(1, count);
}

void ConfigSyncRequestCache::timerEvent(QTimerEvent *event)
{
    if (event->timerId() == m_syncTimer.timerId())
        customRequest();
    else
        QObject::timerEvent(event);
}

void ConfigSyncRequestCache::customRequest()
{
    ConfigSyncBatchRequest request;
    const auto now = m_clock.elapsed();
    while (!m_schedule.isEmpty() && request.data.size() < m_batchCount && m_schedule.firstKey().first <= now) {
        auto it = m_schedule.begin();
        request.data.append(it.value());
        m_configCacheKeys.remove(it.value());
        m_schedule.erase(it);
    }
    armTimer();
    if (!request.data.isEmpty())
        Q_EMIT syncConfigRequest(request);
}
