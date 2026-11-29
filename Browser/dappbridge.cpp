#include "dappbridge.h"

DappBridge::DappBridge(QObject *parent)
    : QObject{parent}, m_dappsDir(AppPaths::dappsPath().toLocalFile())
{
    m_dappsDir.setFilter(QDir::Dirs | QDir::NoDotAndDotDot);
    refreshDapps();
}

void DappBridge::refreshDapps() {
    m_dappsDir.refresh();
    m_dapps = m_dappsDir.entryList();
    emit dappsChanged();
}

void DappBridge::removeDapp(const QString& dappId) {
    QDir targetDir(m_dappsDir.filePath(dappId));

    if (!targetDir.removeRecursively()) {
        qWarning() << "Error deleting:" << targetDir.absolutePath();
    } else refreshDapps();
}
