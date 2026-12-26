// SPDX-FileCopyrightText: 2021 - 2026 Uniontech Software Technology Co.,Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "dconfigresource.h"
#include "dconfigconn.h"
#include "dconfigrefmanager.h"
#include "dconfigfile.h"
#include <QDBusMessage>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QFile>
#include <QDebug>

#include "manager_adaptor.h"

Q_DECLARE_LOGGING_CATEGORY(cfLog);
DCORE_USE_NAMESPACE


DSGConfigResource::DSGConfigResource(const QString &name, const QString &subpath, const QString &localPrefix, QObject *parent)
    : QObject (parent),
      m_key(getGenericResourceKey(name, subpath)),
      m_fileName(name),
      m_subpath(subpath),
      m_localPrefix(localPrefix)
{
}

DSGConfigResource::~DSGConfigResource()
{
    qDeleteAll(m_conns);
    m_conns.clear();

    m_syncRequestCache = nullptr;
    if (!save())
        qCWarning(cfLog) << "Failed to save resource on shutdown" << m_key;

    qDeleteAll(m_files);
    m_files.clear();

    qDeleteAll(m_caches);
    m_caches.clear();
}

bool DSGConfigResource::load(const QString &appid)
{
    return getOrCreateFile(appid);
}

void DSGConfigResource::setSyncRequestCache(ConfigSyncRequestCache *cache)
{
    m_syncRequestCache = cache;
}

DSGConfigConn *DSGConfigResource::getConn(const QString &appid, const uint uid) const
{
    const ConnKey &connKey = getConnKey(appid, uid);
    return m_conns.value(connKey);
}

DSGConfigConn *DSGConfigResource::getConn(const ConnKey &key) const
{
    return m_conns.value(key);
}

DSGConfigConn *DSGConfigResource::createConn(const QString &appid, const uint uid)
{
    const ConnKey &connKey = getConnKey(appid, uid);

    DConfigCache *cache = m_caches.value(connKey);
    std::unique_ptr<DConfigCache> cacheHolder;
    if (!cache) {
        cache = createCache(appid, uid);
        if (!cache) {
            qWarning() << QString("Create cache error for [%1]'s [%2].").arg(uid).arg(connKey);
            return nullptr;
        }

        cacheHolder.reset(cache);
    }

    std::unique_ptr<DSGConfigConn> connPointer(new DSGConfigConn(connKey, this));
    if (qgetenv("DSG_CONFIG_CONNECTION_DISABLE_DBUS").isEmpty()) {
        (void) new DSGConfigManagerAdaptor(connPointer.get());
        QDBusConnection bus = QDBusConnection::systemBus();
        const auto path = connPointer->path();
        if (!bus.registerObject(path, connPointer.get())) {
            qWarning() << QString("Can't register the object %1.").arg(path);
            return nullptr;
        }
    }

    // Add cache to `m_caches` only initialized successful, otherwise it should be deleted.
    if (cacheHolder)
        m_caches.insert(connKey, cacheHolder.release());

    auto conn = connPointer.release();
    m_conns.insert(connKey, conn);
    conn->setResource(this);

    QObject::connect(conn, &DSGConfigConn::releaseChanged, this, &DSGConfigResource::onReleaseChanged);
    QObject::connect(conn, &DSGConfigConn::globalValueChanged, this, &DSGConfigResource::onGlobalValueChanged);
    QObject::connect(conn, &DSGConfigConn::userValueChanged, this, &DSGConfigResource::onUserValueChanged);
    // Directory discovery can wait until the acquireManager reply has been sent.
    QMetaObject::invokeMethod(conn, [this, conn] {
        if (getConn(conn->key()) == conn)
            conn->notifySubpathsChanged();
    }, Qt::QueuedConnection);
    return conn;
}

ConnKey DSGConfigResource::getConnKey(const QString &appid, const uint uid) const
{
    return getConnectionKey(getResourceKey(appid, m_key), uid);
}

int DSGConfigResource::connSize() const
{
    return m_conns.size();
}

/*!
 \brief 重新解析文件
 \return 返回重新解析状态
 */
bool DSGConfigResource::reparseAll()
{
    bool ok = true;
    for (const auto &key : m_files.keys()) {
        if (!reparse(key.section('/', 1, 1)))
            ok = false;
    }
    return ok;
}

bool DSGConfigResource::reparse(const QString &appid)
{
    const auto resourceKey = getResourceKey(appid, m_key);
    auto file = getFile(resourceKey);
    if (!file)
        return true;

    auto candidate = std::make_unique<DConfigFile>(*file);
    auto newMeta = candidate->meta();
    if (!newMeta->load(m_localPrefix)) {
        qCWarning(cfLog) << "Failed to reload" << resourceKey;
        return false;
    }

    const auto oldMeta = file->meta();
    const auto oldKeys = oldMeta->keyList();
    const auto newKeys = newMeta->keyList();
    QSet<QString> keys(oldKeys.begin(), oldKeys.end());
    keys.unite(QSet<QString>(newKeys.begin(), newKeys.end()));

    const auto users = cachesOfTheResource(resourceKey);
    QMap<ConnKey, QStringList> userChanges;
    QStringList globalChanges;
    for (const auto &key : std::as_const(keys)) {
        const bool wasGlobal = oldMeta->flags(key).testFlag(DConfigFile::Global);
        const bool isGlobal = newMeta->flags(key).testFlag(DConfigFile::Global);
        if (wasGlobal || isGlobal) {
            if (wasGlobal != isGlobal || file->value(key) != candidate->value(key))
                globalChanges.append(key);
            continue;
        }
        for (auto cache : users) {
            if (file->value(key, cache) != candidate->value(key, cache))
                userChanges[getConnKey(appid, cache->uid())].append(key);
        }
    }

    // Repair the copy that will be published, not the outgoing global cache.
    if (repairCache(candidate->globalCache(), oldMeta, newMeta) && m_syncRequestCache)
        m_syncRequestCache->pushRequest(ConfigSyncRequestCache::globalKey(resourceKey));
    for (auto cache : users) {
        if (repairCache(cache, oldMeta, newMeta) && m_syncRequestCache)
            m_syncRequestCache->pushRequest(ConfigSyncRequestCache::userKey(getConnKey(appid, cache->uid())));
    }
    m_files[resourceKey] = candidate.release();
    delete file;

    for (const auto &key : std::as_const(globalChanges))
        doGlobalValueChanged(key, resourceKey);
    for (auto it = userChanges.cbegin(); it != userChanges.cend(); ++it) {
        for (const auto &key : it.value())
            notifyUserChange(it.key(), key);
    }
    return true;
}

void DSGConfigResource::onReleaseChanged(const ConnServiceName &service)
{
    auto conn = qobject_cast<DSGConfigConn*>(sender());
    if (conn) {
        emit releaseConn(service, conn->key());
    }
}

bool DSGConfigResource::doSyncConfigCache(const ConfigCacheKey &key)
{
    bool ok = true;
    if (ConfigSyncRequestCache::isUserKey(key)) {
        const auto connKey = ConfigSyncRequestCache::getUserKey(key);
        if (auto cache = getCache(connKey)) {
            ok = cache->save(m_localPrefix);
            // An earlier release may have retained its only dirty copy.
            if (ok && !getConn(connKey) && !isGenericResourceConn(connKey))
                delete m_caches.take(connKey);
        }
    } else if (ConfigSyncRequestCache::isGlobalKey(key)) {
        if (auto file = getFile(ConfigSyncRequestCache::getGlobalKey(key)))
            ok = file->save(m_localPrefix);
    } else {
        return false;
    }

    if (m_syncRequestCache) {
        if (ok)
            m_syncRequestCache->complete(key);
        else
            m_syncRequestCache->retry(key);
    }
    if (!ok)
        qCWarning(cfLog) << "Failed to save cache" << key;
    return ok;
}

bool DSGConfigResource::fallbackToGenericConfig() const
{
    // 判断是否需要fallback到公共配置
    DConfigFile file(NoAppId, m_fileName, m_subpath);
    const bool canFallbackToGeneric = !file.meta()->metaPath(m_localPrefix).isEmpty();
    return canFallbackToGeneric;
}

DConfigCache *DSGConfigResource::noAppidCache(const uint uid) const
{
    return const_cast<DSGConfigResource *>(this)->getOrCreateCache(VirtualInterAppId, uid);
}

DConfigFile *DSGConfigResource::noAppidFile() const
{
    return const_cast<DSGConfigResource *>(this)->getOrCreateFile(VirtualInterAppId);
}

DConfigFile *DSGConfigResource::getOrCreateFile(const QString &appid)
{
    const auto resourceKey = getResourceKey(appid, m_key);
    if (auto file = m_files.value(resourceKey))
        return file;

    std::unique_ptr<DConfigFile> file(new DConfigFile(innerAppidToOuter(appid), m_fileName, m_subpath));
    file->globalCache()->setCachePathPrefix(configPrefixPath() + "/global");
    if (!file->load(m_localPrefix))
        return nullptr;

    m_files.insert(resourceKey, file.get());
    return file.release();
}

DConfigCache *DSGConfigResource::getOrCreateCache(const QString &appid, const uint uid)
{
    const auto connKey = getConnectionKey(getResourceKey(appid, m_key), uid);
    if (auto cache = m_caches.value(connKey))
        return cache;

    if (auto cache = createCache(appid, uid)) {
        m_caches.insert(connKey, cache);
        return cache;
    }
    return nullptr;
}

DConfigCache *DSGConfigResource::createCache(const QString &appid, const uint uid)
{
    const auto resourceKey = getResourceKey(appid, m_key);
    if (auto file = getFile(resourceKey)) {
        std::unique_ptr<DConfigCache> cache(file->createUserCache(uid));
        cache->setCachePathPrefix(configPrefixPath() + QString("/%1").arg(uid));
        if (cache->load(m_localPrefix))
            return cache.release();
    }
    return nullptr;
}

DConfigFile *DSGConfigResource::getFile(const ResourceKey &key) const
{
    return m_files.value(key);
}

DConfigCache *DSGConfigResource::getCache(const ConnKey &key) const
{
    return m_caches.value(key);
}

/*
    @breaf Get all Connectons expect application independent Connection.
*/
QList<DSGConfigConn *> DSGConfigResource::specificAppConns() const
{
    QList<DSGConfigConn *> result;
    for (auto iter = m_conns.begin(); iter != m_conns.end(); ++iter) {
        if (isGenericResourceConn(iter.key()))
            continue;
        result << iter.value();
    }
    return result;
}

bool DSGConfigResource::cacheExist(const ResourceKey &key) const
{
    for (const auto &item : m_caches.keys()) {
        if (getResourceKey(item) == key)
            return true;
    }
    return false;
}

QList<DConfigCache *> DSGConfigResource::cachesOfTheResource(const ResourceKey &resourceKey) const
{
    QList<DConfigCache *> result;
    for (auto iter = m_caches.begin(); iter != m_caches.end(); ++iter) {
        if (getResourceKey(iter.key()) != resourceKey)
            continue;
        result << iter.value();
    }
    return result;
}

QList<DSGConfigConn *> DSGConfigResource::connsOfTheResource(const ResourceKey &resourceKey) const
{
    QList<DSGConfigConn *> result;
    for (auto iter = m_conns.begin(); iter != m_conns.end(); ++iter) {
        if (getResourceKey(iter.key()) != resourceKey)
            continue;
        result << iter.value();
    }
    return result;
}

void DSGConfigResource::onUserValueChanged(const QString &key)
{
    if (auto conn = qobject_cast<DSGConfigConn *>(sender())) {
        if (m_syncRequestCache)
            m_syncRequestCache->pushRequest(ConfigSyncRequestCache::userKey(conn->key()));
        notifyUserChange(conn->key(), key);
    }
}

void DSGConfigResource::notifyUserChange(const ConnKey &connKey, const QString &key)
{
    if (auto conn = getConn(connKey))
        emit conn->valueChanged(key);

    if (!isGenericResourceConn(connKey))
        return;
    const auto uid = getConnectionKey(connKey);
    for (auto conn : specificAppConns()) {
        if (uid == getConnectionKey(conn->key()) && conn->containsWithoutProp(key))
            emit conn->valueChanged(key);
    }
}

void DSGConfigResource::doGlobalValueChanged(const QString &key, const ResourceKey &resourceKey)
{
    for (auto conn : connsOfTheResource(resourceKey))
        emit conn->valueChanged(key);

    if (resourceKey == getResourceKey(VirtualInterAppId, m_key)) {
        for (auto conn : specificAppConns()) {
            if (conn->containsWithoutProp(key))
                emit conn->valueChanged(key);
        }
    }
}

bool DSGConfigResource::repairCache(DConfigCache *cache, DConfigMeta *oldMeta, DConfigMeta *newMeta)
{
    const auto newKeys = newMeta->keyList();
    const QSet<QString> keys(newKeys.begin(), newKeys.end());
    bool changed = false;
    for (const auto &key : oldMeta->keyList()) {
        if (!cache->value(key).isValid())
            continue;
        if (!keys.contains(key) || newMeta->permissions(key) == DConfigFile::ReadOnly
                || oldMeta->flags(key).testFlag(DConfigFile::Global) != newMeta->flags(key).testFlag(DConfigFile::Global)) {
            cache->remove(key);
            changed = true;
        }
    }
    return changed;
}

GenericResourceKey DSGConfigResource::key() const
{
    return m_key;
}

void DSGConfigResource::detachConn(const ConnKey &key)
{
    if (auto conn = m_conns.take(key)) {
        if (qEnvironmentVariableIsEmpty("DSG_CONFIG_CONNECTION_DISABLE_DBUS")) {
            auto bus = QDBusConnection::systemBus();
            if (bus.objectRegisteredAt(conn->path()) == conn)
                bus.unregisterObject(conn->path());
        }
        conn->disconnect(this);
        conn->deleteLater();
    }
}

void DSGConfigResource::discardUser(uint uid)
{
    for (const auto &key : getConnectionsByUid(uid))
        detachConn(key);
    // Fallback caches do not necessarily have a Manager of their own.
    for (const auto &key : m_caches.keys()) {
        if (getConnectionKey(key) == uid)
            delete m_caches.take(key);
    }
}

void DSGConfigResource::removeConn(const ConnKey &connKey)
{
    detachConn(connKey);
    if (doSyncConfigCache(ConfigSyncRequestCache::userKey(connKey)))
        delete m_caches.take(connKey);

    const auto resourceKey = getResourceKey(connKey);
    if (!cacheExist(resourceKey) && doSyncConfigCache(ConfigSyncRequestCache::globalKey(resourceKey)))
        delete m_files.take(resourceKey);
}

bool DSGConfigResource::isEmptyConn() const
{
    return m_conns.count() <= 0;
}

bool DSGConfigResource::save()
{
    bool ok = true;
    for (const auto &key : m_files.keys()) {
        if (!doSyncConfigCache(ConfigSyncRequestCache::globalKey(key)))
            ok = false;
    }
    for (const auto &key : m_caches.keys()) {
        if (!doSyncConfigCache(ConfigSyncRequestCache::userKey(key)))
            ok = false;
    }
    return ok;
}

bool DSGConfigResource::save(const QString &appid)
{
    const auto resourceKey = getResourceKey(appid, m_key);
    bool ok = doSyncConfigCache(ConfigSyncRequestCache::globalKey(resourceKey));
    for (auto cache : cachesOfTheResource(resourceKey)) {
        if (!doSyncConfigCache(ConfigSyncRequestCache::userKey(getConnKey(appid, cache->uid()))))
            ok = false;
    }
    return ok;
}

void DSGConfigResource::onGlobalValueChanged(const QString &key)
{
    if (auto conn = qobject_cast<DSGConfigConn*>(sender())) {
        const auto &resourceKey = getResourceKey(conn->key());
        if (m_syncRequestCache)
            m_syncRequestCache->pushRequest(ConfigSyncRequestCache::globalKey(resourceKey));
        doGlobalValueChanged(key, resourceKey);
    }
}

/*!
 \brief 获取指定用户ID的所有连接
 遍历所有连接，返回属于指定用户的连接键列表
 \a uid 用户ID
 \return 属于该用户的连接键列表
 */
QList<ConnKey> DSGConfigResource::getConnectionsByUid(const uint uid) const
{
    QList<ConnKey> userConnections;
    for (auto iter = m_conns.begin(); iter != m_conns.end(); ++iter) {
        const ConnKey &connKey = iter.key();
        const uint connUid = getConnectionKey(connKey);
        if (connUid == uid) {
            userConnections.append(connKey);
        }
    }
    return userConnections;
}

QString DSGConfigResource::localPrefix() const
{
    return m_localPrefix;
}

void DSGConfigResource::notifySubpathChanged()
{
    for (auto conn : m_conns) {
        if (conn)
            conn->notifySubpathsChanged();
    }
}
