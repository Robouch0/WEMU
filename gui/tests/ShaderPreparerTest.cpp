#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include "EmulatorLauncher.hpp"
#include "ShaderPreparer.hpp"
#include "TitleScanner.hpp"

namespace {
    // Stands for the core (WEMU_CORE_BINARY of this test): answers from files next to it.
    void writeCore(const QByteArray &preparation)
    {
        QFile core(QString::fromUtf8(WEMU_CORE_BINARY));
        core.remove();
        ASSERT_TRUE(core.open(QIODevice::WriteOnly));
        core.write("#!/bin/sh\nhere=$(dirname \"$0\")\nif [ \"$1\" = --shader-states ]; then cat \"$here/fake-states\"; exit; fi\n" + preparation);
        core.close();
        core.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    }
    void writeStates(const QByteArray &lines)
    {
        QFile file(QFileInfo(QString::fromUtf8(WEMU_CORE_BINARY)).dir().filePath("fake-states"));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write(lines);
    }

    struct Library {
            QTemporaryDir directory;
            TitleScanner scanner;
            EmulatorLauncher launcher;
            QString rpx;
            Library()
            {
                QFile file(directory.filePath("demo.rpx"));
                EXPECT_TRUE(file.open(QIODevice::WriteOnly));
                file.close();
                scanner.scanDirectory(directory.path(), false);
                EXPECT_EQ(scanner.rowCount({}), 1);
                rpx = scanner.data(scanner.index(0), TitleScanner::RpxPathRole).toString();
            }
    };
    template<class Condition>
    bool waitUntil(ShaderPreparer &preparer, Condition condition)
    {
        QSignalSpy spy(&preparer, &ShaderPreparer::changed);
        for (int i = 0; i < 100 && !condition(); ++i)
            spy.wait(100);
        return condition();
    }
} // namespace

TEST(ShaderPreparerTest, ReadsTheCoresLinesAndNothingElse)
{
    const auto state = ShaderPreparer::parseState("partial 520 100 3 1075940\n");
    EXPECT_EQ(state.kind, "partial");
    EXPECT_EQ(state.known, 520);
    EXPECT_EQ(state.prepared, 100);
    EXPECT_EQ(state.failed, 3);
    for (const auto *line: {"", "ready", "ready x 1 2 3", "[ERROR] 1 2 3 4"})
        EXPECT_TRUE(ShaderPreparer::parseState(line).kind.isEmpty()) << line;
    int done = -1, total = -1;
    for (const auto *line: {"", "progress 3", "progress 4 3", "progress -1 3", "result 3 0 3 1.0"})
        EXPECT_FALSE(ShaderPreparer::parseProgress(line, done, total)) << line;
    EXPECT_EQ(done, -1);
    EXPECT_TRUE(ShaderPreparer::parseProgress("progress 3 520\n", done, total));
    EXPECT_EQ(done, 3);
    EXPECT_EQ(total, 520);
}

TEST(ShaderPreparerTest, PreparesAGameAndReadsItsNewState)
{
    writeStates("never 0 0 0 0\n"); // never played: its files are read
    writeCore("[ -d \"$WEMU_CONTENT_LAYER\" ] || exit 1\necho 'ready 2 2 0 100' > \"$here/fake-states\"\necho progress 1 2\necho progress 2 2\necho result 2 0 2 0.1\n");
    Library library;
    ShaderPreparer preparer(library.scanner, library.launcher);
    EXPECT_EQ(preparer.state(library.rpx)["kind"], "");
    preparer.start(library.rpx); // its state is not known yet
    EXPECT_FALSE(preparer.running());
    ASSERT_TRUE(waitUntil(preparer, [&] { return preparer.state(library.rpx)["kind"] == "never"; }));
    preparer.start(library.rpx);
    EXPECT_EQ(preparer.current(), library.rpx);
    EXPECT_EQ(preparer.total(), 0);
    ASSERT_TRUE(waitUntil(preparer, [&] { return preparer.state(library.rpx)["kind"] == "ready"; }));
    EXPECT_FALSE(preparer.running());
    EXPECT_EQ(preparer.done(), 2);
    EXPECT_EQ(preparer.total(), 2);
    EXPECT_FALSE(preparer.state(library.rpx)["error"].toBool());
}

TEST(ShaderPreparerTest, StopsWhenAskedAndReportsACrash)
{
    writeStates("never 9 0 0 100\n");
    writeCore("trap 'echo progress 5 9; exit 0' TERM\necho progress 4 9\nwhile :; do sleep 0.05; done\n");
    Library library;
    ShaderPreparer preparer(library.scanner, library.launcher);
    ASSERT_TRUE(waitUntil(preparer, [&] { return preparer.state(library.rpx)["known"] == 9; }));
    preparer.start(library.rpx);
    ASSERT_TRUE(waitUntil(preparer, [&] { return preparer.done() == 4; }));
    QSignalSpy ends(&preparer, &ShaderPreparer::runningChanged);
    preparer.stop();
    EXPECT_TRUE(preparer.stopping());
    EXPECT_TRUE(preparer.running()); // until what it was compiling is saved
    ASSERT_TRUE(waitUntil(preparer, [&] { return !preparer.running(); }));
    EXPECT_EQ(preparer.done(), 5);
    EXPECT_EQ(ends.count(), 1);
    EXPECT_FALSE(preparer.state(library.rpx)["error"].toBool());

    writeCore("exit 3\n");
    preparer.start(library.rpx);
    ASSERT_TRUE(waitUntil(preparer, [&] { return !preparer.running(); }));
    EXPECT_TRUE(preparer.state(library.rpx)["error"].toBool());
}

TEST(ShaderPreparerTest, GoesOnAfterACrashThatLeftSomeProgress)
{
    writeStates("never 9 0 0 100\n");
    // Each try gets three further, then the third one ends.
    writeCore("echo x >> \"$here/fake-tries\"\ndone=$(($(wc -l < \"$here/fake-tries\") * 3))\necho progress $done 9\n"
              "[ $done = 9 ] || kill -KILL $$\n");
    QFile tries(QFileInfo(QString::fromUtf8(WEMU_CORE_BINARY)).dir().filePath("fake-tries"));
    tries.remove();
    Library library;
    ShaderPreparer preparer(library.scanner, library.launcher);
    ASSERT_TRUE(waitUntil(preparer, [&] { return preparer.state(library.rpx)["known"] == 9; }));
    QSignalSpy ends(&preparer, &ShaderPreparer::runningChanged);
    preparer.start(library.rpx);
    ASSERT_TRUE(waitUntil(preparer, [&] { return !preparer.running(); }));
    EXPECT_EQ(preparer.done(), 9);
    EXPECT_EQ(ends.count(), 2); // started and ended once
    EXPECT_FALSE(preparer.state(library.rpx)["error"].toBool());

    writeCore("echo x >> \"$here/fake-tries\"\necho progress 4 9\nkill -KILL $$\n"); // always at the same place
    tries.remove();
    preparer.start(library.rpx);
    ASSERT_TRUE(waitUntil(preparer, [&] { return !preparer.running(); }));
    EXPECT_TRUE(preparer.state(library.rpx)["error"].toBool());
    ASSERT_TRUE(tries.open(QIODevice::ReadOnly));
    EXPECT_EQ(tries.readAll().count('x'), 2);
}

int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    application.setOrganizationName("WEMU-tests");
    application.setApplicationName("ShaderPreparer");
    QTemporaryDir settings;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
