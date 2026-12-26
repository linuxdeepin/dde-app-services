// SPDX-FileCopyrightText: 2021 - 2026 Uniontech Software Technology Co.,Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "dconfigserver.h"
#include "dconfigresource.h"
#include "dconfigconn.h"
#include "dconfigrefmanager.h"
#include <QDBusMessage>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QCoreApplication>
#include <QDebug>
#include <QLoggingCategory>
#include <QDir>
#include <QFile>
#include <algorithm>
#include <cerrno>
#include <sys/stat.h>

#include "configmanager_adaptor.h"
#include "dconfigcatalog.h"
#include "configmanager_internal_adaptor.h"

#define DSG_CONFIG "org.desktopspec.ConfigManager"

#ifndef QT_DEBUG
Q_LOGGING_CATEGORY(cfLog, "dsg.config", QtInfoMsg);
#else
Q_LOGGING_CATEGORY(cfLog, "dsg.config");
#endif

__attribute__((constructor)) // 在库被加载时就执行此函数
static void registerMetaType ()
{
    qRegisterMetaType<ConnServiceName>("ConnServiceName");
    qRegisterMetaType<ConnKey>("ConnKey");
}

DSGConfigServer::DSGConfigServer(QObject *parent)
    : QObject(parent)
    , m_internalCatalog(new DSGConfigCatalog(this))
    , m_refManager(new RefManager(this))
    , m_syncRequestCache(new ConfigSyncRequestCache(this))
{
    connect(this, &DSGConfigServer::releaseResource, this, &DSGConfigServer::onReleaseResource);
    connect(m_refManager, &RefManager::releaseResource, this, &DSGConfigServer::releaseResource);
    connect(this, &DSGConfigServer::tryExit, this, &DSGConfigServer::onTryExit);
    connect(m_syncRequestCache, &ConfigSyncRequestCache::syncConfigRequest, this, &DSGConfigServer::doSyncConfigCache);
}

DSGConfigServer::~DSGConfigServer()
{
    exit();
}

void DSGConfigServer::exit()
{
    if (m_watcher)
        m_watcher->setWatchedServices({});
    m_refManager->destroy();
    qDeleteAll(m_resources);
    m_resources.clear();
    m_syncRequestCache->clear();
}

/*
    \breaf 注册服务到dbus上
    \return 是否注册成功
*/
bool DSGConfigServer::registerService()
{
    (void) new DSGConfigAdaptor(this);
    (void) new DSGConfigInternalAdaptor(m_internalCatalog);

    QDBusConnection bus = QDBusConnection::systemBus();
    if (!bus.registerService(DSG_CONFIG)) {
        QString errorMsg = bus.lastError().message();
        if (errorMsg.isEmpty())
            errorMsg = "maybe it's running";

        qWarning() << QString("Can't register the %1 service, %2.").arg(DSG_CONFIG).arg(errorMsg);
        return false;
    }
    if (!bus.registerObject("/", this)) {
        qWarning() << QString("Can't register to the D-Bus object.");
        return false;
    }
    if (!bus.registerObject("/Internal", m_internalCatalog)) {
        qWarning() << QString("Can't register to the internal D-Bus object.");
        return false;
    }
    return true;
}

DSGConfigCatalog *DSGConfigServer::internalCatalog() const
{
    return m_internalCatalog;
}

void DSGConfigServer::initialize()
{
    // Initialize file signatures to avoid unnecessary updates on first reload
    qCInfo(cfLog()) << "Initializing file signatures on service startup";
    m_fileSignatures = allConfigureFileSignatures(m_localPrefix);
    qCInfo(cfLog()) << "Initialized file signatures completed, size: " << m_fileSignatures.size();
}

/*!
 \brief 获得指定连接key值的连接对象
 \a key 连接对象的唯一ID
 \return
 */
DSGConfigResource *DSGConfigServer::resourceObject(const GenericResourceKey &key) const
{
    return m_resources.value(key);
}

/*!
 \brief 设置延迟释放的时间
 \a ms 延迟释放时间,单位为毫秒
 */
void DSGConfigServer::setDelayReleaseTime(const int ms)
{
    if (ms < 0) {
        QString errorMsg = QString("Negative values are not supported for delayed release time.");
        if (calledFromDBus())
            sendErrorReply(QDBusError::InvalidArgs, errorMsg);
        qCWarning(cfLog()) << qPrintable(errorMsg);
        return;
    }
    m_refManager->setDelayReleaseTime(ms);
}

int DSGConfigServer::delayReleaseTime() const
{
    return m_refManager->delayReleaseTime();
}

void DSGConfigServer::enableVerboseLogging()
{
    QByteArrayList rules{QString("%1.debug=true").arg(cfLog().categoryName()).toLocal8Bit()};
    rules << "dtk.dsg.config.debug=true";
    setLogRules(rules.join(';'));
}

void DSGConfigServer::disableVerboseLogging()
{
    setLogRules("");
}

void DSGConfigServer::setLogRules(const QString &rules)
{
    QByteArrayList result;
    for (auto item : rules.split(";")) {
        result << item.toLocal8Bit();
    }
    QLoggingCategory::setFilterRules(result.join('\n'));
    qCInfo(cfLog(), "Set log filter rules to:\"%s\"", qPrintable(rules));
}

/*!
 \brief 删除指定用户的所有配置数据
 删除指定用户的内存连接、缓存以及文件系统中的配置目录。
 权限控制完全通过D-Bus安全策略实现，无需额外验证。
 \a uid 要删除配置数据的用户ID
 */
void DSGConfigServer::removeUserData(const uint &uid)
{
    m_blockedUsers.insert(uid);
    m_refManager->discardUser(uid);
    m_syncRequestCache->discardUser(uid);
    for (auto resource : m_resources.values()) {
        resource->discardUser(uid);
        releaseIfIdle(resource);
    }

    const auto prefix = configPrefixPath();
    const auto path = QDir::cleanPath(m_localPrefix + "/" + prefix + "/" + QString::number(uid));
    // Only ENOENT means "already gone". Denied access or an invalid
    // parent must not unblock this UID while old data may still exist.
    struct stat st;
    const bool absent = ::lstat(QFile::encodeName(path).constData(), &st) != 0;
    const int errorCode = errno;
    const bool validPrefix = QDir::isAbsolutePath(prefix) && QDir::cleanPath(prefix) != "/";
    const bool removed = validPrefix && (absent ? errorCode == ENOENT
                                                : S_ISDIR(st.st_mode) && QDir(path).removeRecursively());
    if (!removed) {
        const QString error = QString("Cannot remove configuration directory for UID %1").arg(uid);
        qCWarning(cfLog) << error;
        if (calledFromDBus())
            sendErrorReply(QDBusError::Failed, error);
        return;
    }
    m_blockedUsers.remove(uid);
    if (m_enableExit && m_blockedUsers.isEmpty() && m_resources.isEmpty())
        Q_EMIT tryExit();
}

void DSGConfigServer::setLocalPrefix(const QString &localPrefix)
{
    m_localPrefix = localPrefix;
    m_internalCatalog->setLocalPrefix(localPrefix);
}

void DSGConfigServer::setEnableExit(const bool enable)
{
    m_enableExit = enable;
}

int DSGConfigServer::resourceSize() const
{
    return m_resources.size();
}

/*!
 \brief 响应请求配置文件管理连接
 \a 应用程序的唯一ID
 \a 配置文件名
 \a 配置文件子目录
 \return
 */
QDBusObjectPath DSGConfigServer::acquireManager(const QString &appid, const QString &name, const QString &subpath)
{
    if (!calledFromDBus())
        return acquireManagerV2(TestUid, appid, name, subpath);

    const QDBusReply<uint> uid = connection().interface()->serviceUid(message().service());
    if (!uid.isValid()) {
        sendErrorReply(QDBusError::AccessDenied, "Cannot determine caller UID");
        return {};
    }
    return acquireManagerV2(uid.value(), appid, name, subpath);
}

/*!
 \brief 响应请求配置文件管理连接
 \a 用户的唯一ID
 \a 应用程序的唯一ID
 \a 配置文件名
 \a 配置文件子目录
 \return
 */
QDBusObjectPath DSGConfigServer::acquireManagerV2(const uint &uid, const QString &appid, const QString &name, const QString &requestedSubpath)
{
    const auto invalidSegment = [](const QString &part) {
        return part.isEmpty() || part == "." || part == ".." || part.contains('/');
    };
    const QString subpath = requestedSubpath == "/" ? QString() : requestedSubpath;
    const auto parts = subpath.mid(1).split('/');
    if (invalidSegment(name) || appid == VirtualInterAppId || (!appid.isEmpty() && invalidSegment(appid))
            || (!subpath.isEmpty() && (!subpath.startsWith('/') || std::any_of(parts.cbegin(), parts.cend(), invalidSegment)))) {
        if (calledFromDBus())
            sendErrorReply(QDBusError::InvalidArgs, "Invalid configuration identity");
        return {};
    }
    if (m_blockedUsers.contains(uid)) {
        if (calledFromDBus())
            sendErrorReply(QDBusError::Failed, "User data cleanup pending");
        return {};
    }
    struct passwd *pw = getpwuid(uid);
    if (!pw) {
        QString errorMsg = QString("User with UID %1 does not exist.").arg(uid);
        if (calledFromDBus())
            sendErrorReply(QDBusError::Failed, errorMsg);
        qWarning() << qPrintable(errorMsg);
        return QDBusObjectPath();
    }

    const auto &service = calledFromDBus() ? message().service() : "test.service";
    qCDebug(cfLog, "AcquireManager service:%s, uid:%d, appid:%s", qPrintable(service), uid, qPrintable(appid));
    const QString &innerAppid = outerAppidToInner(appid);
    const GenericResourceKey &genericResourceKey = getGenericResourceKey(name, subpath);
    DSGConfigResource *resource = resourceObject(genericResourceKey);
    std::unique_ptr<DSGConfigResource> resourceHolder;
    if (!resource) {
        resource = new DSGConfigResource(name, subpath, m_localPrefix);
        resource->setSyncRequestCache(m_syncRequestCache);
        resourceHolder.reset(resource);
    }
    bool loadStatus = resource->load(innerAppid);
    if (!loadStatus) {
        //error
        QString errorMsg = QString("Can't load resource: %1, for the appid:[%2].").arg(genericResourceKey).arg(appid);
        if (calledFromDBus())
            sendErrorReply(QDBusError::Failed, errorMsg);

        qWarning() << qPrintable(errorMsg);
        return QDBusObjectPath();
    }

    auto conn = resource->getConn(innerAppid, uid);
    if (!conn) {
        conn = resource->createConn(innerAppid, uid);
        if (!conn) {
            QString errorMsg = QString("Can't register Connection object:[%1], for the appid:[%2].").arg(genericResourceKey).arg(appid);
            if (calledFromDBus())
                sendErrorReply(QDBusError::Failed, errorMsg);

            qWarning() << qPrintable(errorMsg);
            return QDBusObjectPath();
        }
        qCInfo(cfLog, "Created connection:%s", qPrintable(conn->path()));
    } else {
        qCInfo(cfLog, "Reuse connection:%s", qPrintable(conn->path()));
    }

    if (resourceHolder) {
        m_resources.insert(genericResourceKey, resourceHolder.release());
        QObject::connect(resource, &DSGConfigResource::releaseConn, this, &DSGConfigServer::onReleaseChanged);
    }

    addConnWatchedService(service);
    m_refManager->refResource(service, conn->key());

    return QDBusObjectPath(conn->path());
}

/*!
 \brief 释放此连接服务使用的指定资源引用
 当一个服务引用了多个资源时,此方法只会释放指定资源的引用,不会影响此服务的其它资源的引用情况.
 \a service 服务名称,关联特定进程
 */
void DSGConfigServer::onReleaseChanged(const ConnServiceName &service, const ConnKey &connKey)
{
    m_refManager->derefResource(service, connKey);

    const auto remainingCount = m_refManager->getRefResourceCountOnTheSR(service, connKey);
    qCInfo(cfLog, "Reduced connection reference service. service:%s, path:%s, remaining reference %d", qPrintable(service), qPrintable(connKey), remainingCount);
}

/*!
 \brief 释放此连接的所有资源
 \a resource 连接名称,一个配置资源的ID
 */
void DSGConfigServer::onReleaseResource(const ConnKey &connKey)
{
    const GenericResourceKey &resourceKey = getGenericResourceKey(connKey);
    auto resource = m_resources.value(resourceKey);
    if (!resource)
        return;
    qCInfo(cfLog, "Remove connection:%s", qPrintable(connKey));
    resource->removeConn(connKey);

    releaseIfIdle(resource);
}

void DSGConfigServer::releaseIfIdle(DSGConfigResource *resource)
{
    if (!resource->isEmptyConn() || !resource->save())
        return;
    m_resources.remove(resource->key());
    resource->deleteLater();
    if (m_enableExit && m_blockedUsers.isEmpty())
        Q_EMIT tryExit();
}

void DSGConfigServer::onTryExit()
{
    const int count = resourceSize();
    qCDebug(cfLog, "Try exit application, resource size:%d", count);

    if (count <= 0) {
        qCInfo(cfLog()) << "Exit application because of not exist resource.";
        exit();
        qApp->quit();
    }
}

void DSGConfigServer::doSyncConfigCache(const ConfigSyncBatchRequest &request)
{
    const QList<ConfigCacheKey> &keys = request.data;
    qCInfo(cfLog, "Do sync config cache, keys count:%d", keys.size());
    const bool refreshAll = std::any_of(keys.cbegin(), keys.cend(), ConfigSyncRequestCache::isGlobalKey);
    QList<DSGConfigConn *> userConnections;
    for (const auto &key : keys) {
        auto resourceKey = getResourceKeyByConfigCache(key);
        const auto genericResourceKey = getGenericResourceKeyByResourceKey(resourceKey);
        if (auto resource = m_resources.value(genericResourceKey)) {
            const bool syncSuccessful = resource->doSyncConfigCache(key);
            if (syncSuccessful && resource->isEmptyConn())
                releaseIfIdle(resource);
            else if (!refreshAll && syncSuccessful) {
                if (auto conn = resource->getConn(ConfigSyncRequestCache::getUserKey(key)))
                    userConnections.append(conn);
            }
        }
    }
    // The sync queue already coalesces requests for each user connection.
    if (refreshAll) {
        updateSubpaths();
    } else {
        for (auto conn : std::as_const(userConnections))
            conn->notifySubpathsChanged();
    }
}

ResourceKey DSGConfigServer::getResourceKeyByConfigCache(const ConfigCacheKey &key)
{
    if (ConfigSyncRequestCache::isUserKey(key)) {
        return getResourceKey(ConfigSyncRequestCache::getUserKey(key));
    } else if (ConfigSyncRequestCache::isGlobalKey(key)){
        return ConfigSyncRequestCache::getGlobalKey(key);
    }
    return ResourceKey();
}

ConfigureId DSGConfigServer::getConfigureIdByPath(const QString &path)
{
    // Use absolute path for parsing, file may not exist (e.g., when deleted)
    const auto &absolutePath = QFileInfo(path).absoluteFilePath();

    auto res = getMetaConfigureId(absolutePath);
    if (res.isInValid()) {
        res = getOverrideConfigureId(absolutePath);
    }
    if (!res.isInValid()) {
        if (isConfigurePath(absolutePath, res.appid))
            return res;
    }
    return ConfigureId();
}

bool DSGConfigServer::isConfigurePath(const QString &path, const QString &appId) const
{
    auto dirs = DConfigMeta::genericMetaDirs(m_localPrefix);
    if (!appId.isEmpty())
        dirs << DConfigMeta::applicationMetaDirs(m_localPrefix, appId);
    dirs << m_localPrefix + "/etc/dsg/configs/overrides";

    // Deleted paths and their parent directories may no longer exist.
    const auto absolute = QFileInfo(path).absoluteFilePath();
    for (const auto &dir : std::as_const(dirs)) {
        if (absolute.startsWith(QDir(dir).absolutePath() + "/"))
            return true;
    }
    return false;
}

QSet<QString> DSGConfigServer::reparsePaths(const QSet<QString> &paths)
{
    QHash<QString, QSet<QString>> candidates;
    for (const auto &path : paths) {
        const auto id = getConfigureIdByPath(path);
        if (id.isInValid())
            continue;
        candidates[id.resource].insert(path);
        // overrides/name/subpath/file.json may be a generic override.
        if (path.contains("/configs/overrides/") && !id.appid.isEmpty())
            candidates[id.appid].insert(path);
    }

    QSet<QString> failed;
    for (auto it = m_resources.cbegin(); it != m_resources.cend(); ++it) {
        // A parent file can supply metadata to multiple active subpaths.
        const auto name = it.key().section('/', 1, 1);
        if (candidates.contains(name) && !it.value()->reparseAll())
            failed.unite(candidates.value(name));
    }
    return failed;
}

/*!
 \brief 文件刷新，
 当描述文件被修改或override目录新增、移除、修改文件时，需要重新解析对应的文件内容，
 提供刷新服务，由配置工具调用来运行时刷新提供的文件访问信息。
 */
std::optional<QString> DSGConfigServer::updateInternal(const QString &path)
{
    qCInfo(cfLog()) << "Update resource:" << path;

    const auto &configureInfo = getConfigureIdByPath(path);
    qCInfo(cfLog, "Update the configuration: appid:[%s], subpath:[%s], configurationid:[%s].",
           qPrintable(configureInfo.appid),
           qPrintable(configureInfo.subpath),
           qPrintable(configureInfo.resource));
    if (configureInfo.isInValid()) {
        return QString("It's illegal resource [%1].").arg(path);
    }

    const auto absolute = QFileInfo(path).absoluteFilePath();
    if (!reparsePaths({absolute}).isEmpty()) {
        m_failedPaths.insert(absolute);
        return QString("Update the resource path[%1] error.").arg(path);
    }
    m_failedPaths.remove(absolute);
    return std::nullopt;
}

void DSGConfigServer::update(const QString &path)
{
    const auto errorMsg = updateInternal(path);
    if (errorMsg) {
        qWarning() << *errorMsg;
        if (calledFromDBus()) {
            sendErrorReply(QDBusError::Failed, *errorMsg);
        }
        return;
    }

    Q_EMIT m_internalCatalog->configurationsChanged();
}

void DSGConfigServer::sync(const QString &path)
{
    qInfo() << "Sync the resource:" << path;

    const auto &configureInfo = getConfigureIdByPath(path);
    if (configureInfo.isInValid()) {
        QString errorMsg = QString("It's illegal resource [%1].").arg(path);
        if (calledFromDBus()) {
            sendErrorReply(QDBusError::Failed, errorMsg);
        }
        qWarning() << qPrintable(errorMsg);
        return;
    }

    qCInfo(cfLog, "Sync the configuration: appid:[%s], subpath:[%s], configurationid:[%s].",
           qPrintable(configureInfo.appid),
           qPrintable(configureInfo.subpath),
           qPrintable(configureInfo.resource));
    const GenericResourceKey resourceKey = getGenericResourceKey(configureInfo.resource, configureInfo.subpath);
    if (auto resource = resourceObject(resourceKey)) {
        qCInfo(cfLog, "Sync the resouce:[%s], for the appid:[%s].", qPrintable(resourceKey), qPrintable(configureInfo.appid));
        const auto &innerAppid = outerAppidToInner(configureInfo.appid);
        if (!resource->save(innerAppid)) {
            const auto error = QString("Failed to save configuration %1").arg(path);
            qCWarning(cfLog) << error;
            if (calledFromDBus())
                sendErrorReply(QDBusError::Failed, error);
        } else {
            releaseIfIdle(resource);
        }
    }
}

/*!
 \brief 添加连接服务监控
 * 当服务退出时,会清空此服务的所有引用资源,即使服务异常退出,DBus也可以检测到.
 \a service 服务名称
 */
void DSGConfigServer::addConnWatchedService(const ConnServiceName & service)
{
    if (!calledFromDBus()) {
        return;
    }
    if (!m_watcher) {
        m_watcher = new QDBusServiceWatcher(this);
        m_watcher->setConnection(connection());
        m_watcher->setWatchMode(QDBusServiceWatcher::WatchForUnregistration);
        connect(m_watcher, &QDBusServiceWatcher::serviceUnregistered, this, [this](const QString &service){

            qCInfo(cfLog, "Remove watchered service:%s", qPrintable(service));
            m_watcher->removeWatchedService(service);
            m_refManager->releaseService(service);
        });
    }
    if (!m_watcher->watchedServices().contains(service)) {
        const auto pid = connection().interface()->servicePid(service);
        const auto uid = connection().interface()->serviceUid(service);
        qCInfo(cfLog) << "Watching" << service
                      << (pid.isValid() ? getProcessNameByPid(pid.value()) : QStringLiteral("unknown"))
                      << (uid.isValid() ? getUserNameByUid(uid.value()) : QStringLiteral("unknown"));
        m_watcher->addWatchedService(service);
    }
}

/*!
 * \brief Reload configuration files by detecting changes and updating them
 *
 */
void DSGConfigServer::reload()
{
    auto current = allConfigureFileSignatures(m_localPrefix);
    QSet<QString> changed = m_failedPaths;
    auto missing = m_fileSignatures.size();
    for (auto it = current.cbegin(); it != current.cend(); ++it) {
        const auto old = m_fileSignatures.constFind(it.key());
        if (old != m_fileSignatures.cend())
            --missing;
        if (old == m_fileSignatures.cend() || old->size != it->size || old->changeTime != it->changeTime)
            changed.insert(it.key());
    }
    // The common case has no deletions and needs no second lookup pass.
    if (missing) {
        for (auto it = m_fileSignatures.cbegin(); it != m_fileSignatures.cend(); ++it) {
            if (!current.contains(it.key()))
                changed.insert(it.key());
        }
    }
    m_fileSignatures.swap(current);
    m_failedPaths = changed.isEmpty() ? QSet<QString>() : reparsePaths(changed);
    if (!m_failedPaths.isEmpty())
        qCWarning(cfLog) << "Pending configuration reloads:" << m_failedPaths.size();

    updateSubpaths();
    if (!changed.isEmpty())
        Q_EMIT m_internalCatalog->configurationsChanged();
}

QHash<QString, DSGConfigServer::FileSignature> DSGConfigServer::allConfigureFileSignatures(const QString &localPrefix)
{
    QHash<QString, FileSignature> signatures;
    // Recursive traversal already includes overrides under each data directory.
    auto dirs = DConfigMeta::genericMetaDirs(localPrefix);
    dirs << localPrefix + "/etc/dsg/configs/overrides";
    dirs.removeDuplicates();
    for (const auto &dir : std::as_const(dirs)) {
        QDirIterator iterator(dir, {"*.json"}, QDir::Files | QDir::Readable, QDirIterator::Subdirectories);
        while (iterator.hasNext()) {
            iterator.next();
            const auto info = iterator.fileInfo();
            signatures.insert(info.absoluteFilePath(), FileSignature{info.size(), info.metadataChangeTime(QTimeZone::UTC)});
        }
    }
    return signatures;
}

void DSGConfigServer::updateSubpaths()
{
    for (auto resource : std::as_const(m_resources)) {
        if (resource)
            resource->notifySubpathChanged();
    }
}
