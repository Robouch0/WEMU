/*
** EPITECH PROJECT, 2026
** core
** File description:
** test_fdux
*/

#include <bit>

#include "TestFixture.hpp"

static constexpr uint32_t TEST_ADDR = 0x02000200;

// LFDUX / STFDUX: double load/store at RA+RB, then RA = EA.

TEST_F(InstructionTest, STFDUX_StoresDoubleAndUpdatesRA)
{
    cpu->m_gpr[1] = TEST_ADDR;
    cpu->m_gpr[2] = 16;
    cpu->m_fpr[3] = 0.1;

    EncodedInstruction inst(0);
    inst.frt = 3;
    inst.ra = 1;
    inst.rb = 2;

    Core::Instruction::STFDUX(*cpu, inst);

    const uint64_t hi = cpu->m_memory.read<uint32_t>(TEST_ADDR + 16);
    const uint64_t lo = cpu->m_memory.read<uint32_t>(TEST_ADDR + 20);
    EXPECT_EQ(std::bit_cast<double>((hi << 32) | lo), 0.1);
    EXPECT_EQ(cpu->m_gpr[1], TEST_ADDR + 16);
}

TEST_F(InstructionTest, LFDUX_LoadsDoubleAndUpdatesRA)
{
    const uint64_t bits = std::bit_cast<uint64_t>(-3.25);
    cpu->m_memory.write<uint32_t>(TEST_ADDR + 8, uint32_t(bits >> 32));
    cpu->m_memory.write<uint32_t>(TEST_ADDR + 12, uint32_t(bits));
    cpu->m_gpr[1] = TEST_ADDR;
    cpu->m_gpr[2] = 8;

    EncodedInstruction inst(0);
    inst.frt = 4;
    inst.ra = 1;
    inst.rb = 2;

    Core::Instruction::LFDUX(*cpu, inst);

    EXPECT_DOUBLE_EQ(cpu->m_fpr[4], -3.25);
    EXPECT_EQ(cpu->m_gpr[1], TEST_ADDR + 8);
}
