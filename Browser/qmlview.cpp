/****************************************************************************
*
* QmlBrowser - Web browser with QML page support
* Copyright (C) 2022 Denis Solomatin <toorion@gmail.com>
*
* This program is free software: you can redistribute it and/or modify
* it under the terms of the GNU General Public License as published by
* the Free Software Foundation, either version 3 of the License, or
* (at your option) any later version.
*
* This program is distributed in the hope that it will be useful,
* but WITHOUT ANY WARRANTY; without even the implied warranty of
* MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
* GNU General Public License for more details.
*
* You should have received a copy of the GNU General Public License
* along with this program.  If not, see <http://www.gnu.org/licenses/>.
****************************************************************************/
#include "qmlview.h"
#include <QQmlEngine>
#include <QQmlContext>
#include <QQmlComponent>
#include <QQuickItem>
#include <QQuickView>
#include <QSplitter>
#include <QQmlApplicationEngine>
#include <QImage>
#include <QNetworkRequest>
#include <QNetworkReply>
#include <QByteArray>
#include "mainwindow.h"
#include "downloadmanagerwidget.h"
#include "browser.h"
#include <QVBoxLayout>
#include <QQuick3D>
#include <QApplication>
#include "apppaths.h"
#include "browsersettings.h"
#include "urlhelper.h"
#include "bookmarklinkmodel.h"
#include "browserpaths.h"



QmlView::QmlView(QSplitter *splitter, QWidget *parent)
    : QWidget(parent)
    , BaseView(splitter)
{
    m_quickView = new QQuickWidget(&m_qmlEngine, parent);
    m_quickView->setResizeMode(QQuickWidget::SizeRootObjectToView);

    // Required for quick3d, but conflict with some datavisualisation which depends on OpenGL 2.1
    m_quickView->setFormat(QQuick3D::idealSurfaceFormat());

    auto layout = new QVBoxLayout();
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(m_quickView);
    setLayout(layout);

    m_networkManagerFactory.setUserAgent(browserSettings->appUserAgent());
    m_quickView->engine()->setNetworkAccessManagerFactory(&m_networkManagerFactory);
    m_api = new ApiWeb(&m_networkManagerFactory, &m_qmlEngine);
    m_qmlEngine.globalObject().setProperty("log", m_qmlEngine.newQObject(m_api->log()));
    
    // Expose fetch globally for ES modules and QML
    // Wrap the ApiWeb fetch method in a JS function
    QJSValue apiObj = m_quickView->engine()->newQObject(m_api);
    QJSValue fetchMethod = apiObj.property("fetch");
    
    if (fetchMethod.isCallable()) {
        m_quickView->engine()->globalObject().setProperty("fetch", fetchMethod);
    } else {
        // Fallback: create wrapper function
        QJSValue fetchWrapper = m_quickView->engine()->evaluate(
            "(function(api) { "
            "    return function fetch(url, options) { "
            "        return api.fetch(url, options); "
            "    }; "
            "})"
        ).call({apiObj});
        m_quickView->engine()->globalObject().setProperty("fetch", fetchWrapper);
    }
    
    // Also expose fetchApi for direct access
    m_quickView->engine()->globalObject().setProperty("fetchApi", m_quickView->engine()->newQObject(m_api->fetchApi()));

    DownloadManagerWidget *downloadManager = (qobject_cast<MainWindow*>(window()))->downloadManagerWidget();
    m_api->qi()->setDownloadManagerWidget(downloadManager);

    QObject::connect(m_quickView->engine(), &QQmlApplicationEngine::warnings, this, [=] (const QList<QQmlError> &warnings) mutable {
        foreach (const QQmlError &error, warnings) {
            m_api->log()->error(error.toString());
        }
    });

    connect(this, &QmlView::titleChanged, dynamic_cast<TabView*>(parent), &TabView::titleChanged);
    connect(this, &QmlView::iconChanged, dynamic_cast<TabView*>(parent), &TabView::iconChanged);
    connect(this, &QmlView::loadFinished, dynamic_cast<TabView*>(parent), &TabView::tabLoadFinished);
    connect(m_api->locationUrl(), &LocationUrl::urlChanged, dynamic_cast<TabView*>(parent), &TabView::setUrl);
}

QmlView::~QmlView()
{
    if(m_dappInstaller) {
        disconnect(m_dappInstaller, nullptr, nullptr, nullptr);
    }
    // Some 3D scenes didn't clean properly, force it
    if(m_contentItem) {
        deepClean(m_contentItem->children());
    }
}

/*!
 *
 * Remote content loading
 *
 */
void QmlView::setUrl(const QUrl &url)
{
    QNetworkRequest req(url);
    m_networkManagerFactory.enableCache(AppPaths::webAppPath(url), this);
    m_networkManagerFactory.setMaxCacheSize(BrowserSettings::instance()->appCacheMaxSize().toInt() * 1024 * 1024);
    m_reply = m_networkManagerFactory.create(this)->get(req);
    connect(m_reply, &QNetworkReply::finished, this, &QmlView::indexLoaded);
}


/*!
 *
 * Local content usage (without cache)
 *
 */
void QmlView::setContent(const QByteArray &content, const QString &mimeType, const QUrl &baseUrl)
{
    (void)mimeType;
    m_url = baseUrl;

    m_api->setLocationUrl(m_url);

    m_component = new QQmlComponent(m_quickView->engine());
    connect(m_component, &QQmlComponent::statusChanged, this, &QmlView::continueLoad);
    m_component->setData(content, baseUrl);

    if (!m_component->errors().isEmpty()) {
        foreach (const QQmlError &error, m_component->errors()) {
            m_api->log()->error(error.toString());
        }
    }
}

void QmlView::continueLoad()
{
    if(m_component->status() == QQmlComponent::Ready) {

        // set LocalStorage path per host / dapps
        m_qmlEngine.setOfflineStoragePath(UrlHelper::urlLocalDataPath(m_url));

        m_context = new QQmlContext(m_quickView->engine()->rootContext());

        AccessRights *accessRights = new AccessRights();
        if(m_url.scheme().compare(INTERNAL_URL_SCHEME, Qt::CaseInsensitive) == 0) {
            accessRights->allowAllInternalAccess();
        }
        m_api->setAccessRights(accessRights);

        connect(m_api->window(), &Window::newWindowRequested, [=] (const QString &url) {
            qobject_cast<TabView*>(mainBrowser.createWindow()->tabWidget->currentWidget())->loadUrl(url);
        });

        connect(m_api->window(), &Window::newTabRequested, this, [=] (const QString &url) {
            MainWindow *mainWindow = qobject_cast<MainWindow*>(window());
            mainWindow->tabWidget->createActiveTab()->loadUrl(url);
        });

        m_context->setContextObject(m_api);
        
        if (m_url == INTERNAL_URL_SCHEME + "://" + BrowserPaths::dappManagerPageName) {
            if (!m_bridge) m_bridge = new DappBridge(this);
            m_context->setContextProperty("dappBridge", m_bridge);
        }

        QObject *component = m_component->beginCreate(m_context);
        if (!component) {
            m_api->log()->error(tr("beginCreate() returned null for  %1").arg(m_url.toString()));
            return;
        }

        m_contentItem = qobject_cast<QQuickItem*>(component);
        if(!m_contentItem) {
            m_api->log()->error(tr("Wrong root object type [%1], instance of Item awaiting").arg(component->metaObject()->className()));
            return;
        }
        m_component->completeCreate();

        m_quickView->engine()->setObjectOwnership(m_component, QQmlEngine::CppOwnership);
        m_quickView->engine()->setObjectOwnership(m_contentItem, QQmlEngine::CppOwnership);
        m_quickView->setContent(m_url, m_component, m_contentItem);

        if(m_contentItem->property("title").isValid()) {
            m_title = m_contentItem->property("title").toString();
            emit titleChanged(m_contentItem->property("title").toString());
        }

        if(m_contentItem->property("description").isValid()) {
            m_description = m_contentItem->property("description").toString();
        }

        if(m_contentItem->property("favicon").isValid()) {
            m_iconUrl = m_url;
            m_iconUrl.setPath('/' + m_contentItem->property("favicon").toString());
            QNetworkReply* reply = m_quickView->engine()->networkAccessManager()->get(QNetworkRequest(m_iconUrl));
            connect(reply, &QNetworkReply::finished, this, [=]() {
                QIcon icon = QIcon(QPixmap::fromImage(QImage::fromData(reply->readAll())));
                reply->close();
                reply->deleteLater();
                emit this->iconChanged(icon);
            });
        }

        // Turn off reloading mode if it's active
        NetworkAccessManagerFactory *namf = static_cast<NetworkAccessManagerFactory*>(m_quickView->engine()->networkAccessManagerFactory());
        namf->setReloading(false);

        emit loadFinished(true);

        // Start DAPP install
        if(!m_installationUrl.isEmpty()) {
            m_dappInstaller = &DappInstaller::instance();

            QUrl dappUrl = UrlHelper::gitToDappUrl(m_installationUrl);
            m_api->qi()->setProgressInfoProperty("url", QVariant::fromValue(m_installationUrl.toString()));
            m_api->qi()->setProgressInfoProperty("dappUrl", QVariant::fromValue(dappUrl));

            connect(m_dappInstaller, &DappInstaller::progressChanged, m_api->qi(), &Qi::setProgress);
            connect(m_dappInstaller, &DappInstaller::progressOutput, m_api->qi(), [this](QString message){
                m_api->log()->debug(message);
            });
            m_dappInstaller->installOrUpdate(m_installationUrl, UrlHelper::urlToLocalPath(dappUrl, true).toLocalFile());
            m_installationUrl = QUrl();
        }
    }

    if (!m_component->errors().isEmpty()) {
        foreach (const QQmlError &error, m_component->errors()) {
            m_api->log()->error(error.toString());
        }
    }

}

void QmlView::deepClean(const QObjectList list)
{
    foreach(auto qObject, list) {
        if(qObject->children().count() > 0) {
            deepClean(qObject->children());
        }
        const char *objectName = qObject->metaObject()->className();
        // This two crashes on destroyed if not deleted previosly
        if(strcmp(objectName, "QQuick3DModel") == 0 || strcmp(objectName, "QQuick3DViewport") == 0) {
            delete qObject;
            return;
        }
    }
}


qreal QmlView::zoomFactor()
{
    return m_contentItem->scale();
}


void QmlView::setZoomFactor(const qreal factor)
{
    m_contentItem->setScale(factor);
    m_contentItem->setHeight(m_quickView->height() * 1.2);
}


void QmlView::toggleDevTools()
{
    if(m_devTools) {
        delete m_devTools;
        m_devTools = nullptr;
    } else {
        m_devTools = new QmlDevTools(m_api->log(), this);
        m_splitter->setStretchFactor(0,3);
        m_splitter->setStretchFactor(1,1);
        m_splitter->addWidget(m_devTools);
    }
}


const QString QmlView::title()
{
    return m_title;
}

const QUrl QmlView::iconUrl()
{
    return m_iconUrl;
}

const QString QmlView::description()
{
    return m_description;
}

void QmlView::navTyped(const QString &text)
{
    m_api->setNavInput(text);
}

bool QmlView::addToBookmark()
{
    return BookmarkLinkModel::addNewItem(m_title, m_url, m_iconUrl, "", description());
}

void QmlView::indexLoaded() {
    m_url = m_reply->url();
    m_api->setLocationUrl(m_url);

    m_component = new QQmlComponent(m_quickView->engine());
    connect(m_component, &QQmlComponent::statusChanged, this,
            &QmlView::continueLoad);

    m_component->setData(m_reply->readAll(), m_url);

    if (!m_component->errors().isEmpty()) {
        foreach (const QQmlError &error, m_component->errors()) {
            m_api->log()->error(error.toString());
        }
    }
}

void QmlView::resizeEvent(QResizeEvent *event) {
    Q_UNUSED(event);
    if (m_api) {
        m_api->window()->setHeight(this->height());
        m_api->window()->setWidth(this->width());
    }
}

void QmlView::reload() {
    m_quickView->setSource(QUrl());
    m_api->log()->clear();
    m_quickView->engine()->clearComponentCache();
    m_networkManagerFactory.setReloading(true);
    setUrl(m_url);
}

