// Tests of the main window, driven through its menus and dialogs. The machines run
// the open-source BIOSes from the repository.
#include "core/disk_image.h"
#include "ui/config_file.h"
#include "ui/main_window.h"
#include "ui/screen_widget.h"

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDialog>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>
#include <QTemporaryDir>
#include <QTimer>

#include <array>
#include <cstdio>
#include <deque>
#include <functional>
#include <initializer_list>
#include <string>
#include <utility>

namespace {

int failures = 0;

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            ++failures;                                                         \
            std::printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #condition); \
        }                                                                       \
    } while (false)

bool waitFor(const std::function<bool()> &condition, int milliseconds)
{
    QElapsedTimer timer;
    timer.start();
    while (!condition()) {
        if (timer.elapsed() > milliseconds)
            return false;
        QApplication::processEvents(QEventLoop::AllEvents, 10);
    }
    return true;
}

void pass(int milliseconds) { waitFor([] { return false; }, milliseconds); }

// Answers the modal dialogs that come up, one after the other. One too many is a
// failure and is closed, so that the test goes on; so is one that does not come.
class Answers {
public:
    using Answer = std::function<void(QDialog *)>;

    explicit Answers(std::initializer_list<Answer> answers) : answers_(answers)
    {
        QObject::connect(&timer_, &QTimer::timeout, &timer_, [this] {
            auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
            if (!dialog || dialog == last_)
                return;
            last_ = dialog;
            CHECK(!answers_.empty());
            if (answers_.empty()) {
                dialog->reject();
                return;
            }
            const Answer answer = std::move(answers_.front());
            answers_.pop_front();
            answer(dialog);
        });
        timer_.start(5);
    }
    ~Answers() { CHECK(answers_.empty()); }

private:
    std::deque<Answer> answers_;
    QTimer timer_;
    QDialog *last_ = nullptr;
};

Answers::Answer press(QMessageBox::StandardButton button)
{
    return [button](QDialog *dialog) {
        auto *box = qobject_cast<QMessageBox *>(dialog);
        CHECK(box && box->button(button));
        box && box->button(button) ? box->button(button)->click() : dialog->reject();
    };
}

Answers::Answer choose(const QString &file)
{
    return [file](QDialog *dialog) {
        auto *files = qobject_cast<QFileDialog *>(dialog);
        CHECK(files);
        if (files)
            files->selectFile(file);
        QMetaObject::invokeMethod(dialog, "accept");
    };
}

// Makes changes in the settings and presses OK.
Answers::Answer change(std::function<void(QDialog *)> changes)
{
    return [changes = std::move(changes)](QDialog *dialog) {
        changes(dialog);
        auto *buttons = dialog->findChild<QDialogButtonBox *>();
        CHECK(buttons && buttons->button(QDialogButtonBox::Ok)->isEnabled());
        dialog->accept();
    };
}

template <typename Widget> Widget *find(QWidget *parent, const std::function<bool(Widget *)> &wanted)
{
    for (Widget *w : parent->findChildren<Widget *>())
        if (wanted(w))
            return w;
    CHECK(!"no such widget");
    return nullptr;
}

void setFloppy(QDialog *settings, const QString &image)  // in drive A, whose row comes first
{
    if (auto *edit = find<QLineEdit>(settings, [](QLineEdit *e) { return e->placeholderText() == "Empty"; }))
        edit->setText(image);
}

void setFloppyType(QDialog *settings, fb::FloppyType type)
{
    if (auto *box = find<QComboBox>(settings, [](QComboBox *b) { return b->findText("360K") >= 0; }))
        box->setCurrentIndex(box->findData(int(type)));
}

void toggleCoprocessor(QDialog *settings)
{
    if (auto *box = find<QCheckBox>(settings, [](QCheckBox *b) { return b->text().contains("math coprocessor"); }))
        box->toggle();
}

QAction *action(MainWindow &window, const QString &text)
{
    for (QAction *a : window.findChildren<QAction *>())
        if (a->text() == text)
            return a;
    CHECK(!"no such action");
    static QAction none;
    return &none;
}

void trigger(MainWindow &window, const QString &text) { action(window, text)->trigger(); }

QMenu *driveA(MainWindow &window)
{
    static QMenu none;
    for (QMenu *menu : window.findChildren<QMenu *>())
        if (menu->title().startsWith("Floppy &A"))
            return menu;
    return &none;
}

bool shows(MainWindow &window, const QString &disk) { return driveA(window)->title() == "Floppy &A: " + disk; }

QString disk(const QDir &dir, const QString &name, const fb::DiskGeometry &geometry)
{
    std::string error;
    CHECK(fb::DiskImage::create(toPath(dir.filePath(name)), geometry, error));
    return dir.filePath(name);
}

EmulatorConfig machine(fb::MachineType type, const char *roms)
{
    EmulatorConfig c;
    c.machine.machine = type;
    c.machine.bios = fb::defaultBios(type);
    c.machine.ramKb = 640;
    c.machine.romDirectory = toPath(QStringLiteral(FLUXBOX_THIRD_PARTY_DIR "/") + roms);
    c.speedPercent = 0;
    return c;
}

bool start(MainWindow &window, const QString &file, const EmulatorConfig &config)
{
    QString error;
    const bool on = saveConfig(file, config, error) && window.openConfig(file) && window.powerOn();
    CHECK(on);
    return on;
}

QByteArray contents(const QString &name)
{
    QFile file(name);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

// Text typed for the user must arrive complete and in order, even if the machine is
// paused in between. The disk sends every key to the serial port.
void testTyping(const QDir &dir)
{
    const QString output = dir.filePath("keys.txt"), image = disk(dir, "keys.img", {40, 2, 9});
    {
        std::array<uint8_t, 512> boot = {
            0xB8, 0xE3, 0x00,  //       mov ax,00E3h    ; 9600 bits per second
            0x31, 0xD2,        //       xor dx,dx
            0xCD, 0x14,        //       int 14h
            0xB0, '>',         //       mov al,'>'
            0xB4, 0x01,        // send: mov ah,1
            0x31, 0xD2,        //       xor dx,dx
            0xCD, 0x14,        //       int 14h
            0x31, 0xC0,        //       xor ax,ax
            0xCD, 0x16,        //       int 16h
            0xEB, 0xF4,        //       jmp send
        };
        boot[510] = 0x55;
        boot[511] = 0xAA;
        std::string error;
        auto open = fb::DiskImage::openFloppy(toPath(image), false, error);
        CHECK(open && open->write(0, 0, 1, boot.data()));
    }
    EmulatorConfig c = machine(fb::MachineType::XtClone, "glabios");
    c.machine.floppies[0].image = toPath(image);
    c.machine.serial[0] = {fb::SerialType::File, toPath(output)};
    MainWindow window;
    if (!start(window, dir.filePath("keys.fluxbox"), c))
        return;
    CHECK(waitFor([&] { return contents(output) == ">"; }, 20000));
    QAction *const pause = action(window, "&Pause");
    pause->setChecked(true);
    pass(50);
    QApplication::clipboard()->setText("abcdefghijklmnopqrstuvwxyz");
    trigger(window, "&Type Clipboard Text");
    QApplication::clipboard()->setText("0123");
    trigger(window, "&Type Clipboard Text");
    pass(1000);  // enough for more keys than the keyboard remembers
    CHECK(contents(output) == ">");
    pause->setChecked(false);
    const QByteArray all = ">abcdefghijklmnopqrstuvwxyz0123";
    waitFor([&] { return contents(output).size() >= all.size(); }, 5000);
    CHECK(contents(output) == all);
}

// The menu says what is in the running machine's drive, not what the settings want
// to be there after the next power-on.
void testDeclinedRestart(const QDir &dir)
{
    const QString small = disk(dir, "d12.img", {80, 2, 15}), large = disk(dir, "d144.img", {80, 2, 18});
    EmulatorConfig c = machine(fb::MachineType::Generic286, "atlas286");
    c.machine.floppies[0].type = fb::FloppyType::M1_2;
    MainWindow window;
    if (!start(window, dir.filePath("declined.fluxbox"), c))
        return;
    CHECK(shows(window, "(empty)"));
    {
        const Answers answers{change([&](QDialog *d) { setFloppyType(d, fb::FloppyType::M1_44); setFloppy(d, large); }),
                              press(QMessageBox::No)};
        trigger(window, "S&ettings...");
    }
    CHECK(shows(window, "(empty)"));
    QAction *const insert = driveA(window)->actions().value(0);
    {
        const Answers answers{choose(large), press(QMessageBox::Ok)};  // it is still a 1.2 MB drive, and says so
        insert->trigger();
    }
    CHECK(shows(window, "(empty)"));
    {
        const Answers answers{choose(small)};
        insert->trigger();
    }
    CHECK(shows(window, "d12.img"));
    window.powerOff();
    CHECK(shows(window, "d144.img"));  // what was chosen for the new drive is not forgotten
    CHECK(window.powerOn() && shows(window, "d144.img"));
    {
        // The drive stays as it is, so this disk goes in at once.
        const Answers answers{change([&](QDialog *d) { toggleCoprocessor(d); setFloppy(d, {}); }), press(QMessageBox::No)};
        trigger(window, "S&ettings...");
    }
    CHECK(shows(window, "(empty)"));
}

void testRejectedFloppy(const QDir &dir)
{
    const QString good = disk(dir, "good.img", {40, 2, 9}), bad = dir.filePath("bad.img");
    QFile file(bad);
    CHECK(file.open(QIODevice::WriteOnly) && file.write(QByteArray(1000, 'x')) == 1000);
    file.close();
    EmulatorConfig c = machine(fb::MachineType::XtClone, "glabios");
    c.machine.floppies[0].image = toPath(good);
    MainWindow window;
    if (!start(window, dir.filePath("rejected.fluxbox"), c))
        return;
    CHECK(shows(window, "good.img"));
    {
        const Answers answers{change([&](QDialog *d) { setFloppy(d, bad); }), press(QMessageBox::Ok)};
        trigger(window, "S&ettings...");
    }
    CHECK(shows(window, "good.img"));
    window.powerOff();
    CHECK(shows(window, "good.img"));

    // Nor is there anything in the drive if the image is bad from the start.
    c.machine.floppies[0].image = toPath(bad);
    const Answers answers{press(QMessageBox::Ok)};
    if (start(window, dir.filePath("rejected.fluxbox"), c))
        CHECK(shows(window, "(empty)"));
}

// The disks in the drives belong to the configuration, so changing them is a change of it.
void testSavedFloppy(const QDir &dir)
{
    const QString file = dir.filePath("saved.fluxbox"), image = disk(dir, "saved.img", {40, 2, 9});
    auto saved = [&] {
        EmulatorConfig c;
        QString error;
        CHECK(loadConfig(file, c, error));
        return c.machine.floppies[0];
    };
    for (bool on : {true, false}) {
        MainWindow window;
        if (!start(window, file, machine(fb::MachineType::XtClone, "glabios")))
            return;
        if (!on)
            window.powerOff();
        QAction *const insert = driveA(window)->actions().value(0), *const eject = driveA(window)->actions().value(1),
                *const protect = driveA(window)->actions().value(2);
        CHECK(!window.isWindowModified());
        {
            const Answers answers{choose(image)};
            insert->trigger();
        }
        CHECK(shows(window, "saved.img") && window.isWindowModified());
        trigger(window, "&Save");
        CHECK(!window.isWindowModified() && fromPath(saved().image) == image);
        {
            const Answers answers{choose(image)};  // the same again
            insert->trigger();
        }
        CHECK(!window.isWindowModified());
        protect->trigger();
        CHECK(window.isWindowModified());
        trigger(window, "&Save");
        CHECK(saved().writeProtect);
        eject->trigger();
        CHECK(shows(window, "(empty)") && window.isWindowModified());
        const Answers answers{press(QMessageBox::Save)};
        window.close();
        CHECK(saved().image.empty() && saved().writeProtect);
    }
}

// A disk dropped on the picture goes into drive A, if there is one.
void testDroppedFloppy(const QDir &dir)
{
    const QString image = disk(dir, "dropped.img", {40, 2, 9});
    for (int drives : {1, 0}) {
        for (bool on : {true, false}) {
            EmulatorConfig c = machine(fb::MachineType::Generic286, "atlas286");
            c.machine.floppyDrives = drives;
            MainWindow window;
            if (!start(window, dir.filePath("dropped.fluxbox"), c))
                return;
            if (!on)
                window.powerOff();
            if (drives) {
                emit window.screen()->fileDropped(image);
                CHECK(shows(window, "dropped.img"));
            } else {
                const Answers answers{press(QMessageBox::Ok)};
                emit window.screen()->fileDropped(image);
                CHECK(shows(window, "(empty)") && !window.isWindowModified());
            }
        }
    }
}

QMenu *cdDrive(MainWindow &window)
{
    static QMenu none;
    for (QMenu *menu : window.findChildren<QMenu *>())
        if (menu->title().startsWith("&CD-ROM"))
            return menu;
    return &none;
}

// The disc in the CD-ROM drive is treated like the ones in the floppy drives.
void testCd(const QDir &dir)
{
    const QString file = dir.filePath("cd.fluxbox"), good = disk(dir, "good.iso", {4, 16, 63}), bad = dir.filePath("bad.iso");
    QFile rubbish(bad);
    CHECK(rubbish.open(QIODevice::WriteOnly) && rubbish.write(QByteArray(1000, 'x')) == 1000);
    rubbish.close();
    auto shown = [](MainWindow &window) { return cdDrive(window)->title().mid(9); };
    auto drive = [](QDialog *settings) {
        return find<QCheckBox>(settings, [](QCheckBox *b) { return b->text().startsWith("IDE drive"); });
    };
    EmulatorConfig c = machine(fb::MachineType::Generic286, "atlas286");
    c.machine.cdrom.fitted = true;
    for (bool on : {true, false}) {
        MainWindow window;
        if (!start(window, file, c))
            return;
        if (!on)
            window.powerOff();
        QAction *const insert = cdDrive(window)->actions().value(0), *const eject = cdDrive(window)->actions().value(1);
        CHECK(shown(window) == "(empty)" && cdDrive(window)->isEnabled() && !eject->isEnabled());
        {
            const Answers answers{choose(good), choose(bad), press(QMessageBox::Ok)};
            insert->trigger();
            CHECK(shown(window) == "good.iso" && window.isWindowModified());
            insert->trigger();
        }
        CHECK(shown(window) == "good.iso");
        trigger(window, "&Save");
        EmulatorConfig saved;
        QString error;
        CHECK(loadConfig(file, saved, error) && fromPath(saved.machine.cdrom.image) == good);
        eject->trigger();
        CHECK(shown(window) == "(empty)" && window.isWindowModified());
        emit window.screen()->fileDropped(good);
        CHECK(shown(window) == "good.iso" && shows(window, "(empty)"));
        if (on) {
            // The drive is still there until the machine is powered on again.
            const Answers answers{change([&](QDialog *d) { drive(d)->setChecked(false); }), press(QMessageBox::No)};
            trigger(window, "S&ettings...");
            CHECK(shown(window) == "good.iso");
            eject->trigger();
            CHECK(shown(window) == "(empty)");
        }
        trigger(window, "&Save");
    }

    // A machine without a drive says so, and one with a bad image starts with the drive empty.
    c.machine.cdrom = {false, {}};
    {
        MainWindow window;
        if (!start(window, file, c))
            return;
        CHECK(shown(window) == "(no drive)" && !cdDrive(window)->isEnabled());
        const Answers answers{press(QMessageBox::Ok)};
        emit window.screen()->fileDropped(good);
    }
    c.machine.cdrom = {true, toPath(bad)};
    MainWindow window;
    const Answers answers{press(QMessageBox::Ok)};
    if (start(window, file, c))
        CHECK(shown(window) == "(empty)");
}

// The CMOS memory goes with the name the configuration has in the end.
void testCmosFile(const QDir &dir)
{
    {
        MainWindow window;
        if (!start(window, dir.filePath("old.fluxbox"), machine(fb::MachineType::Generic286, "atlas286")))
            return;
        const Answers answers{choose(dir.filePath("copy.fluxbox"))};
        trigger(window, "Save &As...");
        window.powerOff();
        CHECK(contents(dir.filePath("copy.nvr")).size() == 64);
        CHECK(!QFile::exists(dir.filePath("old.nvr")));
    }
    {
        MainWindow window;
        const Answers answers{change([](QDialog *d) {
                                  if (auto *box = find<QComboBox>(d, [](QComboBox *b) { return b->findText("Generic 286 PC") >= 0; }))
                                      box->setCurrentIndex(box->findText("Generic 286 PC"));
                                  if (auto *edit = find<QLineEdit>(d, [](QLineEdit *e) { return e->placeholderText() == "Automatic"; }))
                                      edit->setText(FLUXBOX_THIRD_PARTY_DIR "/atlas286");
                              }),
                              press(QMessageBox::Save), choose(dir.filePath("new.fluxbox"))};
        trigger(window, "&New");
        CHECK(window.powerOn());
        window.close();  // asks for a name, and turns the machine off right after that
        CHECK(!window.isPoweredOn());
        CHECK(contents(dir.filePath("new.nvr")).size() == 64);
    }
}

} // namespace

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    const QApplication application(argc, argv);
    QTemporaryDir temporary;
    if (!temporary.isValid()) {
        std::puts("cannot create a temporary folder");
        return 2;
    }
    const QDir dir(temporary.path());
    // The user's own settings are none of our business.
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, temporary.path());
    QApplication::setOrganizationName("fluxBox tests");
    QApplication::setApplicationName("window_tests");
    const std::pair<const char *, void (*)(const QDir &)> tests[] = {
        {"typing", testTyping}, {"declined-restart", testDeclinedRestart},
        {"rejected-floppy", testRejectedFloppy}, {"saved-floppy", testSavedFloppy},
        {"dropped-floppy", testDroppedFloppy}, {"cmos-file", testCmosFile}, {"cd", testCd},
    };
    bool found = false;
    for (const auto &[name, test] : tests) {
        if (argc > 1 && std::string(argv[1]) != name)
            continue;
        found = true;
        test(dir);
    }
    if (!found) {
        std::puts("no such test");
        return 2;
    }
    std::printf(failures ? "%d checks failed\n" : "all checks passed\n", failures);
    return failures ? 1 : 0;
}
