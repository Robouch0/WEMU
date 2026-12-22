#include <addrlib/addrinterface.h>
#include <cstdlib>
#include <gtest/gtest.h>
#include <set>

#include "gfx/LatteSurfaceLayout.hpp"
#include "gfx/SurfaceLayout.hpp"

using namespace Core::Gfx;

// AMD's own calculator for the Latte configuration, as the reference for our addresses.
class SurfaceTileTest : public testing::Test {
    protected:
        ADDR_HANDLE library{};
        void SetUp() override
        {
            ADDR_CREATE_INPUT input{};
            ADDR_CREATE_OUTPUT output{};
            input.size = sizeof(input);
            output.size = sizeof(output);
            input.chipEngine = CIASICIDGFXENGINE_R600;
            input.chipFamily = 0x51;
            input.chipRevision = 71;
            input.regValue.gbAddrConfig = 0x44902;
            input.createFlags.fillSizeFields = 1;
            input.callbacks.allocSysMem = [](const ADDR_ALLOCSYSMEM_INPUT *request) { return std::malloc(request->sizeInBytes); };
            input.callbacks.freeSysMem = [](const ADDR_FREESYSMEM_INPUT *request) {
                std::free(request->pVirtAddr);
                return ADDR_OK;
            };
            ASSERT_EQ(AddrCreate(&input, &output), ADDR_OK);
            library = output.hLib;
        }
        void TearDown() override
        {
            if (library)
                AddrDestroy(library);
        }
        std::uint64_t address(unsigned x, unsigned y, unsigned z, unsigned pitch, unsigned height, unsigned slices, unsigned bpp, unsigned tile,
                              unsigned swizzle) const
        {
            ADDR_COMPUTE_SURFACE_ADDRFROMCOORD_INPUT input{};
            ADDR_COMPUTE_SURFACE_ADDRFROMCOORD_OUTPUT output{};
            input.size = sizeof(input);
            output.size = sizeof(output);
            input.x = x;
            input.y = y;
            input.slice = z;
            input.bpp = bpp;
            input.pitch = pitch;
            input.height = height;
            input.numSlices = slices;
            input.numSamples = input.numFrags = 1;
            input.tileMode = static_cast<AddrTileMode>(tile);
            input.pipeSwizzle = swizzle & 1;
            input.bankSwizzle = swizzle >> 1;
            input.tileIndex = -1;
            EXPECT_EQ(AddrComputeSurfaceAddrFromCoord(library, &input, &output), ADDR_OK);
            return output.addr;
        }
};

TEST_F(SurfaceTileTest, SlicedAddressesMatchTheReferenceInEveryTileMode)
{
    constexpr unsigned pitch = 256, height = 32, slices = 12;
    for (const unsigned tile: {1u, 2u, 3u, 4u, 7u})
        for (const unsigned bpp: {8u, 16u, 32u, 64u, 128u})
            for (const unsigned swizzle: {0u, 5u}) {
                if (swizzle && tile < 4)
                    continue; // only macro tiles select banks and pipes
                SCOPED_TRACE(testing::Message() << "tile " << tile << " bpp " << bpp << " swizzle " << swizzle);
                const std::uint64_t sliceBytes = pitch * height * bpp / 8;
                std::set<std::uint64_t> seen;
                for (unsigned z = 0; z < slices; ++z)
                    for (unsigned y = 0; y < height; ++y)
                        for (unsigned x = 0; x < pitch; ++x) {
                            const auto offset = slicedElementOffset(x, y, z, pitch, sliceBytes, bpp, tile, swizzle << 8);
                            ASSERT_EQ(offset, address(x, y, z, pitch, height, slices, bpp, tile, swizzle)) << x << ',' << y << ',' << z;
                            seen.insert(offset);
                        }
                EXPECT_EQ(seen.size(), std::size_t(pitch) * height * slices);
                EXPECT_EQ(*seen.rbegin() + bpp / 8, sliceBytes * slices);
            }
}

TEST_F(SurfaceTileTest, DefaultVolumesUseThickTilesUnlessTheyAreColorBuffers)
{
    // BotW's scattering table, its noise, and the color grading table of both games.
    const auto table = latteSurfaceLayout(256, 32, 16, 0x820, 2, 0, 0);
    ASSERT_TRUE(table);
    EXPECT_EQ(table->tileMode, 7u);
    EXPECT_EQ(table->pitch, 256u);
    EXPECT_EQ(table->imageSize, 256u * 32 * 16 * 8);
    EXPECT_EQ(latteSurfaceLayout(256, 32, 16, 0x820, 2, 0, 0, 3)->tileMode, 4u);
    const auto grading = latteSurfaceLayout(8, 8, 8, 0x816, 2, 0, 0);
    ASSERT_TRUE(grading);
    EXPECT_EQ(grading->tileMode, 3u); // smaller than a macro tile
    EXPECT_EQ(grading->imageSize, 8u * 8 * 8 * 4);
    // Levels shrink in depth as well; a slice or two cannot fill a thick tile.
    const auto mip = latteSurfaceLayout(32, 32, 32, 1, 2, 7, 1), last = latteSurfaceLayout(32, 32, 32, 1, 2, 7, 5);
    ASSERT_TRUE(mip && last);
    EXPECT_EQ(mip->depth, 16u);
    EXPECT_EQ(last->depth, 1u);
    EXPECT_FALSE(thickTiles(last->tileMode));
}
