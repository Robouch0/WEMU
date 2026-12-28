#pragma once

#include <SDL2/SDL.h>
#include <SDL2/SDL_vulkan.h>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <vulkan/vulkan.h>

#include "gfx/HostPresenter.hpp"
#include "ui/PauseMenu.hpp"

#define GLM_FORCE_RADIANS
#define GLM_FORCE_DEFAULT_ALIGNED_GENTYPES

constexpr std::size_t WIDTH = 1280;
constexpr std::size_t HEIGHT = 720;
constexpr int MAX_FRAMES_IN_FLIGHT = 2;

const std::vector<const char *> deviceExtensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};

namespace Core::Gfx {
    class GpuQuadRasterizer;
    class GpuRenderGraph;
} // namespace Core::Gfx

class Renderer {
    public:
        // Standalone: creates own SDL window, Vulkan instance and surface.
        Renderer() : Renderer(nullptr) {}

        explicit Renderer(std::unique_ptr<Core::Gfx::HostPresenter> presenter) : m_hostPresenter(std::move(presenter))
        {
            if (!m_hostPresenter) {
                initWindow();
                createInstance();
                createSurface();
                initVulkanPipeline();
            }
        }

        // Embedded: takes an externally-owned instance and surface (e.g. from Qt).
        // Does not own or destroy those handles.
        Renderer(VkInstance instance, VkSurfaceKHR surface, uint32_t w, uint32_t h);

        ~Renderer()
        {
            if (!m_hostPresenter)
                cleanup();
        }

        void flip_tv(const std::uint8_t *rgbx, std::uint32_t w, std::uint32_t h, unsigned swapInterval = 1);
        // See HostPresenter::Action::MinimumSwapInterval. The guest's clock has to follow it too.
        [[nodiscard]] unsigned minimumSwapInterval() const { return m_minimumSwapInterval; }
        // GamePad screen. Forwarded only while the host streams it to a remote GamePad; never paces.
        void flip_drc(const std::uint8_t *rgbx, std::uint32_t w, std::uint32_t h);
        // True while a host consumer wants GamePad frames, so callers can skip building them.
        [[nodiscard]] bool drc_wanted() const { return m_hostPresenter && m_drcWanted; }
        // Analog GamePad state (sticks, touch, motion); neutral when no remote GamePad is attached.
        [[nodiscard]] Core::Gfx::GamepadState gamepad_state() const;
        // Next sample of an extra controller (see HostPresenter::takeController). Stays connected
        // while paused, without input.
        [[nodiscard]] Core::Gfx::ControllerState take_controller(std::size_t channel);
        // Whether an extra controller is connected now; its input is left for take_controller.
        [[nodiscard]] bool controller_connected(std::size_t channel) const
        {
            return m_hostPresenter && m_hostPresenter->controller(channel).connected;
        }

        // GPU rasterisation path (WEMU_GPU=1). The Gx2Replayer computes screen-space textured
        // triangles on the CPU and hands them here to be filled on the GPU instead of by the
        // software rasteriser. `xyuv` is `count` vertices of 4 floats each (x,y in framebuffer
        // pixels, u,v in [0,1]); `key` is the guest texture address (for the upload cache).
        void gpuBegin();
        void gpuDrawTriangles(std::uint64_t key, const std::uint8_t *rgba, std::uint32_t tw, std::uint32_t th, const float *xyuv,
                              std::uint32_t count);
        void gpuEnd(std::uint8_t *outRgbx);

        // GPU render-target graph (WEMU_GPU=1). A general GX2->Vulkan compositor: every guest colour
        // buffer is a persistent GPU image, draws render into the currently-bound target, and a draw
        // that samples a colour buffer reads that target's image directly (render-to-texture — MK8's
        // offscreen menu buffers + bloom). `xyuv` is `count` verts of 4 floats (x,y in target pixels,
        // u,v in [0,1]). See Core::Gfx::GpuRenderGraph.
        void gpuBeginFrame();
        void gpuBindTarget(std::uint32_t addr, std::uint32_t w, std::uint32_t h);
        void gpuClearTarget(std::uint32_t addr, std::uint32_t w, std::uint32_t h, const float rgba[4]);
        [[nodiscard]] bool gpuIsTarget(std::uint32_t addr) const;
        void gpuDrawTexture(std::uint64_t key, const std::uint8_t *rgba, std::uint32_t tw, std::uint32_t th, const float *xyuv, std::uint32_t count);
        void gpuDrawTarget(std::uint32_t srcAddr, const float *xyuv, std::uint32_t count);
        void gpuPresentTarget(std::uint32_t scanAddr, std::uint8_t *outRgbx);

        bool poll_events();

        [[nodiscard]] bool pause_requested() const { return m_pauseMenu.state() == Core::UI::PauseMenu::State::PauseRequested; }
        // Called only by the CPU at a safe service boundary, never inside HLE.
        void service_pause(const std::function<void()> &onPaused);
        void record_movie_frame() { m_movieRate.record(Core::UI::FrameRate::Clock::now()); }
        [[nodiscard]] std::uint64_t guest_present_count() const { return m_presentRate.total(); }
        [[nodiscard]] std::uint64_t movie_frame_count() const { return m_movieRate.total(); }

        [[nodiscard]] std::uint32_t get_buttons() const;
        [[nodiscard]] std::uint32_t sample_buttons();

        [[nodiscard]] bool is_open() const { return m_open; }

        void set_title(const std::string &title)
        {
            if (m_window)
                SDL_SetWindowTitle(m_window, title.c_str());
        }
        void show()
        {
            if (m_window) {
                m_open = true;
                SDL_ShowWindow(m_window);
            }
        }
        void hide()
        {
            if (m_window)
                SDL_HideWindow(m_window);
        }

        // Called after the very first vkQueuePresent — use to show the output window
        // exactly when the first real frame is on screen (avoids compositor ghost images).
        void setFirstFrameCallback(std::function<void()> cb) { m_onFirstFrame = std::move(cb); }

        struct QueueFamilyIndices {
                std::optional<uint32_t> graphicsFamily;
                std::optional<uint32_t> presentFamily;

                [[nodiscard]] bool isComplete() const { return graphicsFamily.has_value() && presentFamily.has_value(); }
        };

        struct SwapChainSupportDetails {
                VkSurfaceCapabilitiesKHR capabilities{};
                std::vector<VkSurfaceFormatKHR> formats;
                std::vector<VkPresentModeKHR> presentModes;
        };

    private:
        void processHostCommands(std::chrono::milliseconds wait = {});
        Core::Gfx::HostPresenter::Statistics hostStatistics() const;
        void pacePresentation(unsigned swapInterval = 1);
        void presentFrame(const std::uint8_t *rgbx, std::uint32_t w, std::uint32_t h, bool guestFrame, unsigned swapInterval = 1);
        bool handleHostEvent(const SDL_Event &event);
        void createInstance();

        void initWindow();

        void initVulkanPipeline()
        {
            pickPhysicalDevice();
            createLogicalDevice();
            createSwapChain();
            createImageViews();
            createCommandPool();
            createCommandBuffers();
            createSyncObjects();
            initFlipTV();
        }

        void initFlipTV();

        void createSwapChain();

        void createSurface();

        void pickPhysicalDevice();

        void createLogicalDevice();

        QueueFamilyIndices findQueueFamilies(VkPhysicalDevice device) const;

        static bool checkDeviceExtensionSupport(VkPhysicalDevice device);

        bool isDeviceSuitable(VkPhysicalDevice device) const;

        SwapChainSupportDetails querySwapChainSupport(VkPhysicalDevice device) const;

        static VkSurfaceFormatKHR chooseSwapSurfaceFormat(const std::vector<VkSurfaceFormatKHR> &availableFormats);

        static VkPresentModeKHR chooseSwapPresentMode();

        [[nodiscard]] VkExtent2D chooseSwapExtent(const VkSurfaceCapabilitiesKHR &capabilities) const;

        void createSyncObjects();

        void createPresentSemaphores();

        void createCommandPool();

        void createImage(uint32_t width, uint32_t height, VkFormat format, VkImageTiling tiling, VkImageUsageFlags usage,
                         VkMemoryPropertyFlags properties, VkImage &image, VkDeviceMemory &imageMemory) const;

        VkImageView createImageView(VkImage image, VkFormat format);

        void createImageViews();

        void createTextureImage();

        void createTextureImageView();

        void createTextureSampler();

        void transitionImageLayout(const VkImage &image, VkFormat format, VkImageLayout oldLayout, VkImageLayout newLayout) const;

        [[nodiscard]] VkCommandBuffer beginSingleTimeCommands() const;

        void endSingleTimeCommands(VkCommandBuffer commandBuffer) const;

        void createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties, VkBuffer &buffer,
                          VkDeviceMemory &bufferMemory) const;

        void copyBuffer(VkBuffer srcBuffer, VkBuffer dstBuffer, VkDeviceSize size) const;

        void copyBufferToImage(VkBuffer buffer, VkImage image, uint32_t width, uint32_t height) const;

        void createVertexBuffer();

        void createIndexBuffer();

        void createUniformBuffers();

        [[nodiscard]] uint32_t findMemoryType(uint32_t typeFilter, VkMemoryPropertyFlags properties) const;

        void createCommandBuffers();

        void recordCommandBuffer(VkCommandBuffer commandBuffer, uint32_t imageIndex) const;

        void drawFrame();

        void updateUniformBuffer(uint32_t currentImage) const;

        void recreateSwapChain();

        void cleanupSwapChain() const;

        void cleanupFlipTv() const;

        void cleanup() const;

        SDL_Window *m_window = nullptr;
        VkInstance m_instance;
        VkPhysicalDevice m_physicalDevice;
        VkDevice m_logicalDevice;
        VkSurfaceKHR m_surface;

        VkQueue m_graphicsQueue;
        VkQueue m_presentQueue;

        VkSwapchainKHR m_swapChain;
        std::vector<VkImage> m_swapChainImages;
        VkFormat m_swapChainImageFormat;
        VkExtent2D m_swapChainExtent;
        std::vector<VkImageView> m_swapChainImageViews;
        std::vector<VkFramebuffer> m_swapChainFramebuffers;
        VkRenderPass m_renderPass;

        VkDescriptorSetLayout m_descriptorSetLayout;
        VkDescriptorPool m_descriptorPool;
        std::vector<VkDescriptorSet> m_descriptorSets;

        VkPipelineLayout m_pipelineLayout;
        VkPipeline m_graphicsPipeline;

        VkImage m_textureImage;
        VkImageView m_textureImageView;
        VkSampler m_textureSampler;
        VkDeviceMemory m_textureImageMemory;

        VkCommandPool m_commandPool;
        std::vector<VkCommandBuffer> m_commandBuffers;

        std::vector<VkSemaphore> m_imageAvailableSemaphores;
        std::vector<VkSemaphore> m_renderFinishedSemaphores;
        std::vector<VkFence> m_inFlightFences;

        VkBuffer m_vertexBuffer;
        VkDeviceMemory m_vertexBufferMemory;

        VkBuffer m_indexBuffer;
        VkDeviceMemory m_indexBufferMemory;

        std::vector<VkBuffer> m_uniformBuffers;
        std::vector<VkDeviceMemory> m_uniformBuffersMemory;
        std::vector<void *> m_uniformBuffersMapped;

        uint32_t m_currentFrame = 0;

        std::vector<VkBuffer> m_tvStagingBuffers;
        std::vector<VkDeviceMemory> m_tvStagingMemories;
        std::vector<void *> m_tvStagingMapped;
        VkImage m_tvImage = VK_NULL_HANDLE;
        VkDeviceMemory m_tvImageMemory = VK_NULL_HANDLE;
        bool m_tvImageInitialized = false;
        Core::UI::PauseMenu m_pauseMenu;
        std::unique_ptr<Core::Gfx::HostPresenter> m_hostPresenter;
        std::uint32_t m_hostButtons{};
        bool m_drcWanted{};
        bool m_frameLimit{true};
        unsigned m_minimumSwapInterval{};
        std::deque<std::uint32_t> m_hostButtonSamples;
        Core::UI::FrameRate m_presentRate, m_movieRate;
        std::vector<std::uint8_t> m_pauseBackground;
        std::uint32_t m_lastGameSlot{};
        bool m_haveGameFrame{}, m_pacingReady{};
        Core::UI::FrameRate::Clock::time_point m_lastFlip{}; // scheduled time of the last present

        Core::Gfx::GpuQuadRasterizer *m_gpuQuad = nullptr; // lazily created on first gpuBegin(); freed in cleanup()
        Core::Gfx::GpuRenderGraph *m_gpuGraph = nullptr; // lazily created on first gpuBeginFrame(); freed in cleanup()

        bool m_framebufferResized = false;
        bool m_open = true;
        bool m_embedded = false;
        uint32_t m_surfaceWidth = WIDTH;
        uint32_t m_surfaceHeight = HEIGHT;

        std::function<void()> m_onFirstFrame;
};
