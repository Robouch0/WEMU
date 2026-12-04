#include "TestFixture.hpp"
#include "cpu/interpreter/SyscallHandler.hpp"
#include "hle/Coreinit.hpp"
#include "hle/Padscore.hpp"

namespace {
    class PadscoreTest : public InstructionTest {
        protected:
            void SetUp() override
            {
                InstructionTest::SetUp();
                RegisterCoreinitFunctions();
            }
            std::uint32_t call(const char *name, std::uint32_t a = 0, std::uint32_t b = 0, std::uint32_t c = 0, std::uint32_t d = 0)
            {
                cpu->m_gpr[3] = a;
                cpu->m_gpr[4] = b;
                cpu->m_gpr[5] = c;
                cpu->m_gpr[6] = d;
                Core::syscallHandler.get(name)(*cpu);
                return cpu->m_gpr[3];
            }
    };
    constexpr auto scratch = Core::Memory::ApplicationCode + 0x10000;
} // namespace

TEST(PadscoreMapping, VpadButtonsBecomeProControllerButtons)
{
    using Core::Padscore::proButtons;
    constexpr std::array<float, 2> centered{};
    EXPECT_EQ(proButtons(0, centered, centered), 0u);
    EXPECT_EQ(proButtons(0x8000 | 0x4000 | 0x2000 | 0x1000, centered, centered), 0x10u | 0x40u | 0x08u | 0x20u); // A B X Y
    EXPECT_EQ(proButtons(0x0800 | 0x0400 | 0x0200 | 0x0100, centered, centered), 0x02u | 0x8000u | 0x01u | 0x4000u); // D-pad
    EXPECT_EQ(proButtons(0x0080 | 0x0040 | 0x0020 | 0x0010, centered, centered), 0x80u | 0x04u | 0x2000u | 0x200u); // ZL ZR L R
    EXPECT_EQ(proButtons(0x0008 | 0x0004 | 0x0002, centered, centered), 0x400u | 0x1000u | 0x800u); // + - Home
    EXPECT_EQ(proButtons(0x20000 | 0x40000, centered, centered), 0x10000u | 0x20000u); // stick clicks
}

TEST(PadscoreMapping, SticksPastHalfTiltAddEmulatedDirections)
{
    using Core::Padscore::proButtons;
    EXPECT_EQ(proButtons(0, {0.49f, -0.49f}, {}), 0u);
    EXPECT_EQ(proButtons(0, {-1.f, 1.f}, {}), 0x00040000u | 0x00200000u); // left stick left + up
    EXPECT_EQ(proButtons(0, {}, {0.5f, -0.5f}), 0x00800000u | 0x01000000u); // right stick right + down
}

TEST_F(PadscoreTest, WithoutHostControllersEveryChannelIsEmpty)
{
    for (std::uint32_t channel = 0; channel < 4; ++channel) {
        cpu->m_memory.write<std::uint32_t>(scratch, 0x1F);
        EXPECT_EQ(call("WPADProbe", channel, scratch), std::uint32_t(-1));
        EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(scratch), 0xFDu); // WPAD_EXT_DEV_NOT_FOUND
        EXPECT_EQ(call("KPADReadEx", channel, scratch + 0x100, 1, scratch + 4), 0u);
        EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(scratch + 4), std::uint32_t(-2)); // KPAD_ERROR_INVALID_CONTROLLER
    }
    EXPECT_EQ(call("KPADReadEx", 7, scratch + 0x100, 1, scratch + 4), 0u);
    EXPECT_EQ(call("WPADProbe", 7, 0), std::uint32_t(-1));
}

TEST_F(PadscoreTest, ConnectCallbackReturnsThePreviousOne)
{
    EXPECT_EQ(call("KPADSetConnectCallback", 1, 0x02000100), 0u);
    EXPECT_EQ(call("KPADSetConnectCallback", 1, 0x02000200), 0x02000100u);
    EXPECT_EQ(call("WPADSetConnectCallback", 1, 0), 0x02000200u);
    EXPECT_EQ(call("KPADSetConnectCallback", 9, 0x02000100), 0u);
}

TEST_F(PadscoreTest, ExtensionAndSamplingCallbacksReturnThePreviousOne)
{
    EXPECT_EQ(call("WPADSetExtensionCallback", 0, 0x02000300), 0u);
    EXPECT_EQ(call("WPADSetExtensionCallback", 0, 0x02000400), 0x02000300u);
    EXPECT_EQ(call("KPADSetSamplingCallback", 2, 0x02000500), 0u);
    EXPECT_EQ(call("WPADSetSamplingCallback", 2, 0), 0x02000500u);
    EXPECT_EQ(call("WPADSetExtensionCallback", 9, 0x02000300), 0u);
}

TEST_F(PadscoreTest, InfoOfAnEmptyChannelIsNoController)
{
    EXPECT_EQ(call("WPADGetInfo", 0, scratch), std::uint32_t(-1));
    EXPECT_EQ(call("WPADGetInfoAsync", 1, scratch, 0), std::uint32_t(-1));
    EXPECT_EQ(call("WPADGetInfo", 9, scratch), std::uint32_t(-1));
}
