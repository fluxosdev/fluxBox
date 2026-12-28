#include "ui/main_window.h"
#include "ui/portable.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QIcon>
#include <QProxyStyle>
#include <QSettings>

#ifdef _WIN32
#include <windows.h>
#include <timeapi.h>
#endif

namespace {

// Tapping Alt must reach the emulated keyboard, not the menu bar.
class FluxBoxStyle : public QProxyStyle {
public:
    int styleHint(StyleHint hint, const QStyleOption *option, const QWidget *widget,
                  QStyleHintReturn *data) const override
    {
        if (hint == SH_MenuBar_AltKeyNavigation)
            return 0;
        return QProxyStyle::styleHint(hint, option, widget, data);
    }
};

} // namespace

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QApplication::setOrganizationName("fluxBox");
    QApplication::setApplicationName("fluxBox");
    QApplication::setApplicationVersion(FLUXBOX_VERSION);
    QApplication::setWindowIcon(QIcon(":/fluxbox.png"));
    QApplication::setStyle(new FluxBoxStyle);
    if (isPortable()) {
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, QApplication::applicationDirPath());
    }
#ifdef _WIN32
    timeBeginPeriod(1);  // 2 ms emulation slices need better than 15 ms sleeps
#endif

    QCommandLineParser parser;
    parser.setApplicationDescription("Emulator of the IBM PC, PC/XT and PC/AT and their clones");
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addPositionalArgument("config", "Configuration to open and power on (.fluxbox)", "[config]");
    parser.process(app);

    MainWindow window;
    window.show();
    if (const QStringList files = parser.positionalArguments(); !files.isEmpty()) {
        if (window.openConfig(files.first()))
            window.powerOn();
    } else {
        window.openLastConfig();
    }
    const int result = app.exec();
#ifdef _WIN32
    timeEndPeriod(1);
#endif
    return result;
}
