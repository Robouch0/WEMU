#include "DisplaySync.hpp"
#include <QQuickWindow>
#include <QSurfaceFormat>

DisplaySync::DisplaySync(QQuickWindow &) {}
DisplaySync::~DisplaySync() = default;

void DisplaySync::setDefault(bool enabled)
{
    if (enabled)
        return;
    auto format = QSurfaceFormat::defaultFormat();
    format.setSwapInterval(0);
    QSurfaceFormat::setDefaultFormat(format);
}

void DisplaySync::setEnabled(bool) {}
