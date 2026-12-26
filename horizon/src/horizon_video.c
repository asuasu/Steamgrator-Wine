/* Windows draw into a shadow copy of the screen, so partial updates never show a stale buffer.
 * No Wine headers here: libnx also defines Handle and Mutex. Never open the libnx console too, it holds the same
 * window. */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include <hzposix.h>
#define VK_USE_PLATFORM_VI_NN
#include <vulkan/vulkan.h>

#define SCREEN_W 1280
#define SCREEN_H 720

static Framebuffer fb;
static uint32_t *shadow;
static int state;  /* 0 closed, 1 framebuffer, 2 Vulkan presenter, 3 overlay presenter, -1 failed */
static int gdi_on_top;  /* a focused GDI window goes over the game */
static int overlay_failed;
static NWindow overlay_win;
static int overlay_win_open;
static int vulkan_owner;  /* a Vulkan surface has the window: GDI draws nothing */
static int close_registered;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned long presents;
static void video_close(void);

/* "starting" picture, up until the game shows something */
extern uint32_t *horizon_splash_create( const char *title, const char *name, const char *cover, const char *fonts );
extern void horizon_splash_animate( uint32_t *px, uint64_t ms );
static uint32_t *splash;        /* goes to the screen instead of the shadow */
static const uint32_t *notice;  /* horizon_remote.c: replaces everything else while the PC is away */
static u64 splash_t0;
static volatile int splash_running;
static Thread splash_thread;
static void splash_end( const char *why );

/* the arrow shows once the stick moves it, GDI only */
static int cursor_x = SCREEN_W / 2, cursor_y = SCREEN_H / 2, cursor_visible;

static const char *const cursor_shape[] =
{
    "X",
    "XX",
    "X.X",
    "X..X",
    "X...X",
    "X....X",
    "X.....X",
    "X......X",
    "X.......X",
    "X........X",
    "X.....XXXXX",
    "X..X..X",
    "X.X X..X",
    "XX  X..X",
    "X    X..X",
    "     X..X",
    "      XX",
};

/* win32u copies the pointer into the game's swapchain image, since the screen has one layer.
 * Returns 1 when shown. Image is w x h, 0 = transparent. */
int horizon_video_cursor( int *x, int *y, int *w, int *h, const uint32_t **pixels )
{
    enum { CW = 11, CH = sizeof(cursor_shape) / sizeof(cursor_shape[0]) };
    static uint32_t image[CW * CH];
    static int built;
    int row, col, shown;

    if (!built)
    {
        for (row = 0; row < CH; row++)
            for (col = 0; cursor_shape[row][col] && col < CW; col++)
                image[row * CW + col] = cursor_shape[row][col] == 'X' ? 0xff000000u :
                                        cursor_shape[row][col] == '.' ? 0xffffffffu : 0;
        built = 1;
    }
    pthread_mutex_lock( &lock );
    *x = cursor_x;
    *y = cursor_y;
    shown = cursor_visible;
    pthread_mutex_unlock( &lock );
    *w = CW;
    *h = CH;
    *pixels = image;
    return shown;
}

static void draw_cursor( uint32_t *buf, int stride )
{
    int row, col;

    if (!cursor_visible) return;
    for (row = 0; row < (int)(sizeof(cursor_shape) / sizeof(cursor_shape[0])); row++)
    {
        int y = cursor_y + row;
        if (y >= SCREEN_H) break;
        for (col = 0; cursor_shape[row][col]; col++)
        {
            int x = cursor_x + col;
            if (x >= SCREEN_W) break;
            if (cursor_shape[row][col] == 'X') buf[(intptr_t)y * stride + x] = 0xff000000u;
            else if (cursor_shape[row][col] == '.') buf[(intptr_t)y * stride + x] = 0xffffffffu;
        }
    }
}

/* Vulkan presenter, for when the framebuffer can't open: its GPU session is refused
 * once OunceVK has the process's one. needs lock */
static struct
{
    VkInstance inst;
    VkSurfaceKHR surf;
    /* OunceVK's exported one looks itself up in the last instance created, which may lack VK_KHR_surface (Zink's).
     * Take it from this instance instead. */
    PFN_vkDestroySurfaceKHR destroy_surface;
    VkDevice dev;
    VkQueue queue;
    VkSwapchainKHR swapchain;
    VkImage images[16];
    uint32_t image_count;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkBuffer buf;
    VkDeviceMemory mem;
    uint32_t *map;
    VkFence fence;
    int swap_rb;  /* swapchain is BGRA, the shadow is RGBA */
} vk;

static void vk_close(void)
{
    if (vk.dev)
    {
        vkDeviceWaitIdle( vk.dev );
        if (vk.fence) vkDestroyFence( vk.dev, vk.fence, NULL );
        if (vk.pool) vkDestroyCommandPool( vk.dev, vk.pool, NULL );
        if (vk.map) vkUnmapMemory( vk.dev, vk.mem );
        if (vk.buf) vkDestroyBuffer( vk.dev, vk.buf, NULL );
        if (vk.mem) vkFreeMemory( vk.dev, vk.mem, NULL );
        if (vk.swapchain) vkDestroySwapchainKHR( vk.dev, vk.swapchain, NULL );
        vkDestroyDevice( vk.dev, NULL );
    }
    if (vk.surf && vk.destroy_surface) vk.destroy_surface( vk.inst, vk.surf, NULL );
    if (vk.inst) vkDestroyInstance( vk.inst, NULL );
    memset( &vk, 0, sizeof(vk) );
}

#define VK_CHECK(step, call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS && r_ != VK_INCOMPLETE) { \
    fprintf( stderr, "horizon video: vulkan presenter: %s failed %d\n", step, r_ ); goto fail; } } while (0)

static int vk_open( NWindow *win )
{
    static const char *inst_exts[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_NN_VI_SURFACE_EXTENSION_NAME };
    static const char *dev_exts[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    VkViSurfaceCreateInfoNN sci = { VK_STRUCTURE_TYPE_VI_SURFACE_CREATE_INFO_NN };
    PFN_vkCreateViSurfaceNN create_vi;
    VkPhysicalDevice pds[4];
    uint32_t pd_count = 4, qf_count = 16, fmt_count = 32, i, qf = ~0u, mem_type = ~0u;
    VkQueueFamilyProperties qfs[16];
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    VkSurfaceCapabilitiesKHR caps;
    VkSurfaceFormatKHR fmts[32];
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkColorSpaceKHR color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    VkSwapchainCreateInfoKHR swci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryRequirements req;
    VkPhysicalDeviceMemoryProperties memprops;
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    void *map;

    app.apiVersion = VK_API_VERSION_1_1;
    app.pApplicationName = "wine-horizon-gdi";
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = inst_exts;
    VK_CHECK( "vkCreateInstance", vkCreateInstance( &ici, NULL, &vk.inst ) );

    if (!(create_vi = (PFN_vkCreateViSurfaceNN)vkGetInstanceProcAddr( vk.inst, "vkCreateViSurfaceNN" )))
    {
        fprintf( stderr, "horizon video: vulkan presenter: no vkCreateViSurfaceNN\n" );
        goto fail;
    }
    vk.destroy_surface = (PFN_vkDestroySurfaceKHR)vkGetInstanceProcAddr( vk.inst, "vkDestroySurfaceKHR" );
    sci.window = win;
    VK_CHECK( "vkCreateViSurfaceNN", create_vi( vk.inst, &sci, NULL, &vk.surf ) );

    VK_CHECK( "vkEnumeratePhysicalDevices", vkEnumeratePhysicalDevices( vk.inst, &pd_count, pds ) );
    if (!pd_count) { fprintf( stderr, "horizon video: vulkan presenter: no GPU\n" ); goto fail; }
    vkGetPhysicalDeviceQueueFamilyProperties( pds[0], &qf_count, qfs );
    for (i = 0; i < qf_count && qf == ~0u; i++)
    {
        VkBool32 present = VK_FALSE;
        if (!(qfs[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT))) continue;
        if (vkGetPhysicalDeviceSurfaceSupportKHR( pds[0], i, vk.surf, &present ) == VK_SUCCESS && present) qf = i;
    }
    if (qf == ~0u) { fprintf( stderr, "horizon video: vulkan presenter: no queue can present\n" ); goto fail; }

    qci.queueFamilyIndex = qf;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = dev_exts;
    VK_CHECK( "vkCreateDevice", vkCreateDevice( pds[0], &dci, NULL, &vk.dev ) );
    vkGetDeviceQueue( vk.dev, qf, 0, &vk.queue );

    VK_CHECK( "surface caps", vkGetPhysicalDeviceSurfaceCapabilitiesKHR( pds[0], vk.surf, &caps ) );
    if (vkGetPhysicalDeviceSurfaceFormatsKHR( pds[0], vk.surf, &fmt_count, fmts ) < 0) fmt_count = 0;
    for (i = 0; i < fmt_count; i++)
        if (fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM) { format = fmts[i].format; color_space = fmts[i].colorSpace; break; }
    for (i = 0; i < fmt_count && format == VK_FORMAT_UNDEFINED; i++)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM) { format = fmts[i].format; color_space = fmts[i].colorSpace; vk.swap_rb = 1; }
    if (format == VK_FORMAT_UNDEFINED || !(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
        caps.minImageExtent.width > SCREEN_W || caps.minImageExtent.height > SCREEN_H ||
        caps.maxImageExtent.width < SCREEN_W || caps.maxImageExtent.height < SCREEN_H)
    {
        fprintf( stderr, "horizon video: vulkan presenter: surface unusable (%u formats, usage 0x%x, extent %ux%u-%ux%u)\n",
                 fmt_count, caps.supportedUsageFlags, caps.minImageExtent.width, caps.minImageExtent.height,
                 caps.maxImageExtent.width, caps.maxImageExtent.height );
        goto fail;
    }
    if (!(caps.supportedCompositeAlpha & alpha))
        for (alpha = 1; alpha && !(caps.supportedCompositeAlpha & alpha); alpha <<= 1);

    swci.surface = vk.surf;
    swci.minImageCount = caps.minImageCount < 2 ? 2 : caps.minImageCount;
    if (caps.maxImageCount && swci.minImageCount > caps.maxImageCount) swci.minImageCount = caps.maxImageCount;
    swci.imageFormat = format;
    swci.imageColorSpace = color_space;
    swci.imageExtent.width = SCREEN_W;
    swci.imageExtent.height = SCREEN_H;
    swci.imageArrayLayers = 1;
    swci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    swci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    swci.preTransform = caps.currentTransform;
    swci.compositeAlpha = alpha;
    swci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    swci.clipped = VK_TRUE;
    VK_CHECK( "vkCreateSwapchainKHR", vkCreateSwapchainKHR( vk.dev, &swci, NULL, &vk.swapchain ) );
    vk.image_count = 16;
    VK_CHECK( "vkGetSwapchainImagesKHR", vkGetSwapchainImagesKHR( vk.dev, vk.swapchain, &vk.image_count, vk.images ) );

    bci.size = SCREEN_W * SCREEN_H * sizeof(uint32_t);
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VK_CHECK( "vkCreateBuffer", vkCreateBuffer( vk.dev, &bci, NULL, &vk.buf ) );
    vkGetBufferMemoryRequirements( vk.dev, vk.buf, &req );
    vkGetPhysicalDeviceMemoryProperties( pds[0], &memprops );
    for (i = 0; i < memprops.memoryTypeCount && mem_type == ~0u; i++)
        if ((req.memoryTypeBits & (1u << i)) && (memprops.memoryTypes[i].propertyFlags &
            (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
            (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) mem_type = i;
    if (mem_type == ~0u) { fprintf( stderr, "horizon video: vulkan presenter: no host-visible memory\n" ); goto fail; }
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mem_type;
    VK_CHECK( "vkAllocateMemory", vkAllocateMemory( vk.dev, &mai, NULL, &vk.mem ) );
    VK_CHECK( "vkBindBufferMemory", vkBindBufferMemory( vk.dev, vk.buf, vk.mem, 0 ) );
    VK_CHECK( "vkMapMemory", vkMapMemory( vk.dev, vk.mem, 0, VK_WHOLE_SIZE, 0, &map ) );
    vk.map = map;

    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = qf;
    VK_CHECK( "vkCreateCommandPool", vkCreateCommandPool( vk.dev, &pci, NULL, &vk.pool ) );
    cai.commandPool = vk.pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    VK_CHECK( "vkAllocateCommandBuffers", vkAllocateCommandBuffers( vk.dev, &cai, &vk.cmd ) );
    VK_CHECK( "vkCreateFence", vkCreateFence( vk.dev, &fci, NULL, &vk.fence ) );

    fprintf( stderr, "horizon video: vulkan presenter %dx%d format %d, %u images, queue family %u\n",
             SCREEN_W, SCREEN_H, format, vk.image_count, qf );
    return 1;

fail:
    vk_close();
    return 0;
}

static int vk_present(void)
{
    VkCommandBufferBeginInfo begin = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    VkBufferImageCopy region;
    VkSubmitInfo submit = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    VkPresentInfoKHR present = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
    VkResult res;
    uint32_t index, i;
    const uint32_t *image = notice ? notice : splash ? splash : shadow;

    res = vkAcquireNextImageKHR( vk.dev, vk.swapchain, UINT64_MAX, VK_NULL_HANDLE, vk.fence, &index );
    if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR)
    {
        fprintf( stderr, "horizon video: vulkan presenter: acquire failed %d\n", res );
        return 0;
    }
    vkWaitForFences( vk.dev, 1, &vk.fence, VK_TRUE, UINT64_MAX );
    vkResetFences( vk.dev, 1, &vk.fence );

    if (!vk.swap_rb) memcpy( vk.map, image, SCREEN_W * SCREEN_H * sizeof(uint32_t) );
    else
        for (i = 0; i < SCREEN_W * SCREEN_H; i++)
        {
            uint32_t p = image[i];
            vk.map[i] = (p & 0xff00ff00u) | ((p >> 16) & 0xffu) | ((p & 0xffu) << 16);
        }
    draw_cursor( vk.map, SCREEN_W );

    vkResetCommandBuffer( vk.cmd, 0 );
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer( vk.cmd, &begin );
    barrier.srcAccessMask = 0;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = vk.images[index];
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier( vk.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                          0, NULL, 0, NULL, 1, &barrier );
    memset( &region, 0, sizeof(region) );
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1;
    region.imageExtent.width = SCREEN_W;
    region.imageExtent.height = SCREEN_H;
    region.imageExtent.depth = 1;
    vkCmdCopyBufferToImage( vk.cmd, vk.buf, vk.images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region );
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = 0;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    vkCmdPipelineBarrier( vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                          0, NULL, 0, NULL, 1, &barrier );
    vkEndCommandBuffer( vk.cmd );

    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &vk.cmd;
    if ((res = vkQueueSubmit( vk.queue, 1, &submit, vk.fence )))
    {
        fprintf( stderr, "horizon video: vulkan presenter: submit failed %d\n", res );
        return 0;
    }
    vkWaitForFences( vk.dev, 1, &vk.fence, VK_TRUE, UINT64_MAX );
    vkResetFences( vk.dev, 1, &vk.fence );

    present.swapchainCount = 1;
    present.pSwapchains = &vk.swapchain;
    present.pImageIndices = &index;
    res = vkQueuePresentKHR( vk.queue, &present );
    if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR)
    {
        fprintf( stderr, "horizon video: vulkan presenter: present failed %d\n", res );
        return 0;
    }
    return 1;
}

/* VI2 shows one layer per endpoint and the game holds the default window's.
 * So a second window gets its own layer, swapped in while a GDI window has the focus. needs lock */
static void overlay_close(void)
{
    Vi2Layer *layer;
    Vi2Display *display;
    Vi2Endpoint endpoint;
    Result rc;

    vk_close();
    if (overlay_win_open)
    {
        nwindowClose( &overlay_win );
        overlay_win_open = 0;
    }
    rc = nwindowGetVi2Layer( nwindowGetDefault(), &layer );
    if (R_SUCCEEDED(rc)) rc = nwindowGetVi2Display( nwindowGetDefault(), &display );
    if (R_SUCCEEDED(rc))
    {
        vi2CreateEndpoint( &endpoint, display, "default" );
        rc = vi2SelectLayer( layer, &endpoint );
    }
    fprintf( stderr, "horizon video: overlay closed after %lu presents, game layer selected again rc=0x%x\n",
             presents, rc );
    state = 0;
}

static int overlay_open(void)
{
    Result rc;

    static int no_second_window;

    if (overlay_failed) return 0;
    rc = no_second_window ? 1 : nwindowCreateForDisplay( &overlay_win, "default" );
    if (!no_second_window) fprintf( stderr, "horizon video: overlay window on display \"default\" rc=0x%x\n", rc );
    if (R_SUCCEEDED(rc)) overlay_win_open = 1;
    if (R_FAILED(rc) || !vk_open( &overlay_win ))
    {
        if (overlay_win_open) nwindowClose( &overlay_win );
        overlay_win_open = 0;
        no_second_window = 1;
        /* 0x1272: this session already has display "default" open. Use a second swapchain on the default window,
         * the game isn't presenting while a modal box has the focus. */
        if (!vk_open( nwindowGetDefault() ))
        {
            fprintf( stderr, "horizon video: overlay on the default window failed too\n" );
            overlay_failed = 1;
            return 0;
        }
        fprintf( stderr, "horizon video: overlay presents on the default window (game's layer)\n" );
    }
    state = 3;
    if (!close_registered++) atexit( video_close );
    return 1;
}

/* needs lock */
static void fb_close(void)
{
    if (state == 3)
    {
        overlay_close();
        return;
    }
    if (state == 2)
    {
        vk_close();
        state = 0;
        fprintf( stderr, "horizon video: vulkan presenter closed after %lu presents\n", presents );
        return;
    }
    if (state != 1) return;
    framebufferClose( &fb );
    state = 0;
    fprintf( stderr, "horizon video: framebuffer closed after %lu presents\n", presents );
}

static void video_close(void)
{
    int i;

    pthread_mutex_lock( &lock );
    splash_end( "exit" );
    fb_close();
    state = -1;
    pthread_mutex_unlock( &lock );
    for (i = 0; i < 50 && splash_running; i++) svcSleepThread( 10000000LL );
}

/* needs lock */
static int video_open(void)
{
    Result rc;

    if (vulkan_owner)
    {
        static int told;
        if (state == 3) return 1;
        if (gdi_on_top && !state && shadow && overlay_open()) return 1;
        if (!told++) fprintf( stderr, "horizon video: GDI draw skipped, a Vulkan surface owns the screen\n" );
        return 0;
    }
    if (state) return state > 0;
    state = -1;
    if (!shadow && !(shadow = calloc( SCREEN_W * SCREEN_H, sizeof(*shadow) ))) return 0;
    rc = framebufferCreate( &fb, nwindowGetDefault(), SCREEN_W, SCREEN_H, PIXEL_FORMAT_RGBA_8888, 2 );
    if (R_SUCCEEDED(rc)) rc = framebufferMakeLinear( &fb );
    fprintf( stderr, "horizon video: framebuffer %dx%d rc=0x%x\n", SCREEN_W, SCREEN_H, rc );
    if (R_FAILED(rc))
    {
        if (!vk_open( nwindowGetDefault() )) return 0;
        state = 2;
        if (!close_registered++) atexit( video_close );
        return 1;
    }
    state = 1;
    if (!close_registered++) atexit( video_close );
    return 1;
}

/* needs lock, video open */
static void present_locked(void)
{
    const uint32_t *image = notice ? notice : shadow;
    uint32_t *dst, *out;
    u32 stride;
    int row;

    if (state == 2 || state == 3)
    {
        if (vk_present() && !presents++) fprintf( stderr, "horizon video: presenting via Vulkan\n" );
    }
    else if (state == 1 && (out = framebufferBegin( &fb, &stride )))
    {
        if (stride == SCREEN_W * sizeof(uint32_t))
            memcpy( out, image, SCREEN_W * SCREEN_H * sizeof(uint32_t) );
        else
            for (row = 0, dst = out; row < SCREEN_H; row++, dst = (uint32_t *)((char *)dst + stride))
                memcpy( dst, image + (intptr_t)row * SCREEN_W, SCREEN_W * sizeof(uint32_t) );
        draw_cursor( out, stride / sizeof(uint32_t) );
        framebufferEnd( &fb );
        presents++;
    }
}

/* Goes through the Vulkan presenter: the framebuffer's GPU session would keep the game's Vulkan from starting.
 * A blank window leaves it up, games open one long before their first frame. SG_SPLASH=0 turns it off. */

/* needs lock */
static void splash_end( const char *why )
{
    if (!splash) return;
    fprintf( stderr, "horizon video: starting picture gone after %lu ms: %s\n",
             (unsigned long)(armTicksToNs( armGetSystemTick() - splash_t0 ) / 1000000), why );
    free( splash );
    splash = NULL;
}

static void splash_main( void *arg )
{
    int up = 1;
    (void)arg;
    while (up)
    {
        svcSleepThread( 33000000LL );
        pthread_mutex_lock( &lock );
        if ((up = splash && state == 2))
        {
            horizon_splash_animate( splash, armTicksToNs( armGetSystemTick() - splash_t0 ) / 1000000 );
            if (!(up = vk_present())) splash_end( "the presenter failed" );
        }
        pthread_mutex_unlock( &lock );
    }
    splash_running = 0;
}

/* main thread, before Wine starts */
void horizon_video_splash_start(void)
{
    const char *title = getenv( "SG_SPLASH_TITLE" ), *off = getenv( "SG_SPLASH" );
    u64 t0 = armGetSystemTick();
    Result rc;

    if (!title || (off && off[0] == '0')) return;  /* only games started by the app */
    pthread_mutex_lock( &lock );
    if (!state && !vulkan_owner &&
        (splash = horizon_splash_create( title, getenv( "SG_SPLASH_NAME" ), "sdmc:/steamgrator/wine/splash.bin",
                                         "sdmc:/steamgrator/overlay/font%d.ttf" )))
    {
        splash_t0 = armGetSystemTick();
        if (vk_open( nwindowGetDefault() ))
        {
            state = 2;
            if (!close_registered++) atexit( video_close );
            if (!vk_present()) splash_end( "the presenter failed" );
        }
        else splash_end( "no Vulkan presenter" );
    }
    if (splash)
    {
        /* above the main thread (0x2c): it loads for long and equal priorities don't take turns */
        splash_running = 1;
        rc = threadCreate( &splash_thread, splash_main, NULL, NULL, 0x40000, 0x2b, -2 );
        if (R_SUCCEEDED( rc )) rc = threadStart( &splash_thread );
        if (R_FAILED( rc )) splash_running = 0;  /* still picture then */
        fprintf( stderr, "horizon video: starting picture up in %lu ms, thread rc=0x%x\n",
                 (unsigned long)(armTicksToNs( armGetSystemTick() - t0 ) / 1000000), rc );
    }
    pthread_mutex_unlock( &lock );
}

/* px is SCREEN_W x SCREEN_H and stays valid until the call with NULL. win32u draws it over a Vulkan game. */
void horizon_video_notice( const uint32_t *px )
{
    pthread_mutex_lock( &lock );
    if (px != notice)
    {
        notice = px;
        /* the splash thread shows it by itself */
        if (!splash && state > 0 && (px || shadow) && (!vulkan_owner || state == 3)) present_locked();
    }
    pthread_mutex_unlock( &lock );
}

/* GDI draws nothing until horizon_video_release_window */
void *horizon_video_take_window(void)
{
    pthread_mutex_lock( &lock );
    splash_end( "a Vulkan surface" );
    fb_close();
    vulkan_owner++;
    pthread_mutex_unlock( &lock );
    fprintf( stderr, "horizon video: window taken by a Vulkan surface\n" );
    return nwindowGetDefault();
}

void horizon_video_release_window(void)
{
    pthread_mutex_lock( &lock );
    if (vulkan_owner) vulkan_owner--;
    if (!vulkan_owner && state == 3) overlay_close();
    pthread_mutex_unlock( &lock );
    fprintf( stderr, "horizon video: Vulkan surface gone\n" );
}

/* 1 = focused window is a GDI one over the Vulkan game */
void horizon_video_set_gdi_on_top( int on )
{
    pthread_mutex_lock( &lock );
    if (on != gdi_on_top)
    {
        gdi_on_top = on;
        fprintf( stderr, "horizon video: focus %s\n", on ? "on a GDI window over the game" : "back on the game" );
        if (!on && state == 3) overlay_close();
        else if (on && vulkan_owner && video_open()) present_locked();
    }
    pthread_mutex_unlock( &lock );
}

void horizon_video_size( int *width, int *height )
{
    *width = SCREEN_W;
    *height = SCREEN_H;
}

void horizon_video_blit( int x, int y, const uint32_t *src, int src_stride, int width, int height )
{
    int row, col, blank = 1;

    if (x < 0) { src -= x; width += x; x = 0; }
    if (y < 0) { src -= (intptr_t)y * src_stride; height += y; y = 0; }
    if (x + width > SCREEN_W) width = SCREEN_W - x;
    if (y + height > SCREEN_H) height = SCREEN_H - y;
    if (width <= 0 || height <= 0) return;

    pthread_mutex_lock( &lock );
    /* keep the shadow current, a window can go over the game later */
    if (!shadow && !(shadow = calloc( SCREEN_W * SCREEN_H, sizeof(*shadow) )))
    {
        pthread_mutex_unlock( &lock );
        return;
    }
    for (row = 0; row < height; row++)
    {
        const uint32_t *s = src + (intptr_t)row * src_stride;
        uint32_t *d = shadow + (intptr_t)(y + row) * SCREEN_W + x;
        for (col = 0; col < width; col++)
        {
            uint32_t p = s[col];  /* 0x00RRGGBB -> bytes R,G,B,A */
            if ((p ^ src[0]) & 0xffffff) blank = 0;
            d[col] = 0xff000000u | (p & 0x0000ff00u) | ((p >> 16) & 0xffu) | ((p & 0xffu) << 16);
        }
    }
    if (splash && !blank) splash_end( "a window drew" );
    if (!splash && video_open())
    {
        present_locked();
        if (presents == 1) fprintf( stderr, "horizon video: first present (%d,%d %dx%d)\n", x, y, width, height );
    }
    pthread_mutex_unlock( &lock );
}

void horizon_video_clear( int x, int y, int width, int height )
{
    int row, col;

    if (x < 0) { width += x; x = 0; }
    if (y < 0) { height += y; y = 0; }
    if (x + width > SCREEN_W) width = SCREEN_W - x;
    if (y + height > SCREEN_H) height = SCREEN_H - y;
    if (width <= 0 || height <= 0) return;

    pthread_mutex_lock( &lock );
    if (shadow)
    {
        for (row = 0; row < height; row++)
        {
            uint32_t *d = shadow + (intptr_t)(y + row) * SCREEN_W + x;
            for (col = 0; col < width; col++) d[col] = 0xff000000u;
        }
        if (!splash && state > 0 && (!vulkan_owner || state == 3)) present_locked();
    }
    pthread_mutex_unlock( &lock );
}

/* Polled from the GUI thread's message loop.
 * Touch: first finger is the pointer. Left stick moves it too while no game owns the screen, L3 clicks. */
static PadState pad;
static int input_ready;
static u64 last_tick;
static float stick_fx, stick_fy, wheel_f;
static u64 pad_held;
static int wheel_steps;   /* wheel notches not sent yet */
/* A game that reads XInput owns the pad: no mouse or keyboard from it. Set by the first poll and kept. */
static int pad_claimed;
volatile int horizon_trace_on;  /* nro_main.c drops "fex: " log lines while 0 */
static u64 kbd_mask;
static void kbd_poll( u64 held );
static int kbd_hides_pad( void );

/* Joy-Con 2 as a mouse, through the Nmouse service (already in screen pixels).
 * While it tracks, its buttons and the sticks are left out of the pad keys, so one press isn't two things. */
static int nmouse_ready;
static int nmouse_have;
static HidNmouseHandle nmouse_handle;
static u64 nmouse_last_sample, nmouse_retry_tick, nmouse_active_until;
static s32 nmouse_x = -1, nmouse_y = -1;
static u32 nmouse_buttons;
static int nmouse_active;          /* tracked within the last second */

/* needs lock. Returns buttons: bit 0 left, bit 1 right */
static int nmouse_poll( u64 now, float dt, int *redraw )
{
    HidNmouseState states[16];
    size_t total = 0, i;
    int wheel = 0, b = 0;

    if (nmouse_ready <= 0) return 0;
    if (!nmouse_have)
    {
        if (now < nmouse_retry_tick) return 0;
        nmouse_retry_tick = now + armNsToTicks( 1000000000ULL );
        if (R_FAILED( hidGetMergedNmouseHandle( &nmouse_handle ) )) return 0;
        nmouse_have = 1;
        fprintf( stderr, "horizon input: Joy-Con/USB mouse pointer found\n" );
    }
    if (R_FAILED( hidGetNmouseStates( nmouse_handle, states, 16, &total ) ))
    {
        nmouse_have = 0;
        nmouse_active = 0;
        return 0;
    }
    if (total && states[0].sampling_number != nmouse_last_sample)
    {
        for (i = 0; i < total && states[i].sampling_number != nmouse_last_sample; i++)
        {
            if (states[i].flags & 2) nmouse_active_until = now + armNsToTicks( 1000000000ULL );
            if (states[i].wheel_delta_y) wheel += states[i].wheel_delta_y > 0 ? 1 : -1;
        }
        nmouse_last_sample = states[0].sampling_number;
        nmouse_buttons = states[0].buttons;
        if ((states[0].x != nmouse_x || states[0].y != nmouse_y) && nmouse_x >= 0 && now < nmouse_active_until)
        {
            cursor_x = states[0].x < 0 ? 0 : states[0].x >= SCREEN_W ? SCREEN_W - 1 : states[0].x;
            cursor_y = states[0].y < 0 ? 0 : states[0].y >= SCREEN_H ? SCREEN_H - 1 : states[0].y;
            cursor_visible = 1;
            *redraw = 1;
        }
        nmouse_x = states[0].x;
        nmouse_y = states[0].y;
    }
    if ((now < nmouse_active_until) != nmouse_active)
        fprintf( stderr, "horizon input: Joy-Con mouse %s\n", nmouse_active ? "idle" : "tracking" );
    nmouse_active = now < nmouse_active_until;
    if (!nmouse_active) return 0;
    /* up to ~12 notches/s, like the right stick */
    if (wheel)
    {
        wheel_f += (wheel > 0 ? 1.0f : -1.0f) * 0.012f * dt;
        if ((int)wheel_f)
        {
            wheel_steps += (int)wheel_f;
            wheel_f -= (int)wheel_f;
        }
    }
    if (nmouse_buttons & HidMouseButton_Left) b |= 1;
    if (nmouse_buttons & HidMouseButton_Right) b |= 2;
    return b;
}

/* needs lock. From the GUI thread or the first XInput poll */
static void input_init_locked( void )
{
    Result rc;

    if (input_ready) return;
    padConfigureInput( 1, HidNpadStyleSet_NpadStandard );
    padInitializeDefault( &pad );
    rc = hidSetTouchScreenOutputRanges( SCREEN_W, SCREEN_H );
    hidInitializeTouchScreen();
    fprintf( stderr, "horizon input: pad + touch ready (touch ranges %dx%d rc=0x%x)\n", SCREEN_W, SCREEN_H, rc );
    rc = hidInitializeNmouse( NULL, 0, SCREEN_W, SCREEN_H, HidNmousePointerType_Default );
    if (R_SUCCEEDED( rc ))
        hidSetMergedNmouseSourceTypes( HidNmouseType_JoyLeft | HidNmouseType_JoyRight | HidNmouseType_StandardMouse );
    nmouse_ready = R_SUCCEEDED( rc ) ? 1 : -1;
    fprintf( stderr, "horizon input: Joy-Con mouse (Nmouse) rc=0x%x\n", rc );
    last_tick = armGetSystemTick();
    input_ready = 1;
}

static volatile int kbd_full_busy;
static volatile int touch_mute;     /* ignore touches until the finger lifts (keyboard closing) */

/* 1 when the pointer moved or its button changed. buttons bit 0 = left */
int horizon_input_poll( int *x, int *y, int *buttons )
{
    static int last_x = -1, last_y = -1, last_buttons;
    static int touch_logged;
    HidTouchScreenState touch;
    int b = 0, redraw = 0, changed;
    u64 now;
    float dt;

    pthread_mutex_lock( &lock );
    input_init_locked();
    if (touch_mute && !kbd_full_busy)
    {
        HidTouchScreenState t;
        memset( &t, 0, sizeof(t) );
        if (hidGetTouchScreenStates( &t, 1 ) && t.count == 0) touch_mute = 0;  /* lifted: touches count again */
    }
    now = armGetSystemTick();
    dt = (float)armTicksToNs( now - last_tick ) / 1000000.0f;
    last_tick = now;
    if (dt > 50.0f) dt = 50.0f;

    padUpdate( &pad );
    memset( &touch, 0, sizeof(touch) );
    if (hidGetTouchScreenStates( &touch, 1 ) && touch.count > 0 && touch_mute)
    {
        /* the finger that pressed the keyboard's OK is still down, not a click on the game */
    }
    else if (touch.count > 0)
    {
        int tx = touch.touches[0].x, ty = touch.touches[0].y;
        if (touch_logged < 3)
        {
            touch_logged++;
            fprintf( stderr, "horizon input: touch at %d,%d\n", tx, ty );
        }
        cursor_x = tx < 0 ? 0 : tx >= SCREEN_W ? SCREEN_W - 1 : tx;
        cursor_y = ty < 0 ? 0 : ty >= SCREEN_H ? SCREEN_H - 1 : ty;
        b |= 1;
        if (cursor_visible) redraw = 1;
    }
    else if ((b = nmouse_poll( now, dt, &redraw )) || nmouse_active)
    {
    }
    else if (!pad_claimed)
    {
        HidAnalogStickState stick = padGetStickPos( &pad, 0 );
        float sx = stick.x / (float)JOYSTICK_MAX, sy = -stick.y / (float)JOYSTICK_MAX;
        float mag = sx * sx + sy * sy;

        if (mag > 0.15f * 0.15f)
        {
            /* up to ~1000 px/s, gentle near the dead zone */
            float speed = mag * 1.0f;
            stick_fx += sx * speed * dt;
            stick_fy += sy * speed * dt;
            if ((int)stick_fx || (int)stick_fy)
            {
                cursor_x += (int)stick_fx;
                cursor_y += (int)stick_fy;
                stick_fx -= (int)stick_fx;
                stick_fy -= (int)stick_fy;
                if (cursor_x < 0) cursor_x = 0;
                if (cursor_x >= SCREEN_W) cursor_x = SCREEN_W - 1;
                if (cursor_y < 0) cursor_y = 0;
                if (cursor_y >= SCREEN_H) cursor_y = SCREEN_H - 1;
                cursor_visible = 1;
                redraw = 1;
            }
        }
        if (padGetButtons( &pad ) & HidNpadButton_StickL) b |= 1;
        if (padGetButtons( &pad ) & HidNpadButton_ZR) b |= 2;
    }
    kbd_poll( padGetButtons( &pad ) );
    pad_held = (pad_claimed || kbd_hides_pad()) ? 0 : padGetButtons( &pad ) & ~kbd_mask;
    /* R3 toggles the FEX syscall trace log, Minus + R3 once a game owns the pad */
    {
        static int r3_was_down;
        u64 held = padGetButtons( &pad );
        int r3 = (held & HidNpadButton_StickR) && (!pad_claimed || (held & HidNpadButton_Minus));
        if (r3 && !r3_was_down)
        {
            horizon_trace_on = !horizon_trace_on;
            fprintf( stderr, "nro: syscall trace %s (R3)\n", horizon_trace_on ? "on" : "off" );
        }
        r3_was_down = r3;
    }
    /* these are mouse clicks now, not Shift/Ctrl/Alt */
    if (nmouse_active) pad_held &= ~(u64)(HidNpadButton_L | HidNpadButton_R | HidNpadButton_ZL | HidNpadButton_ZR);
    if (!pad_claimed && !nmouse_active)
    {
        /* up to ~12 notches/s */
        HidAnalogStickState rs = padGetStickPos( &pad, 1 );
        float ry = rs.y / (float)JOYSTICK_MAX;
        if (ry > 0.3f || ry < -0.3f)
        {
            wheel_f += ry * 0.012f * dt;
            if ((int)wheel_f)
            {
                wheel_steps += (int)wheel_f;
                wheel_f -= (int)wheel_f;
            }
        }
        else wheel_f = 0;
    }

    changed = cursor_x != last_x || cursor_y != last_y || b != last_buttons || wheel_steps;
    if (changed && b != last_buttons && cursor_visible) redraw = 1;
    if (redraw && state > 0 && (!vulkan_owner || state == 3)) present_locked();
    *x = last_x = cursor_x;
    *y = last_y = cursor_y;
    *buttons = last_buttons = b;
    pthread_mutex_unlock( &lock );
    return changed;
}

/* Console keyboard over the game, toggled with Minus + L3. Text goes to the game as typed characters.
 * OK also sends Enter, cancel only hides it. The game reads a neutral pad meanwhile.
 * If the inline applet doesn't start, the full-screen one runs on its own thread. */
#define KBD_COMBO (HidNpadButton_Minus | HidNpadButton_StickL)
enum { KBD_NONE, KBD_INLINE, KBD_FULL, KBD_FAILED };
static int kbd_mode;              /* needs lock */
static int kbd_visible;           /* up, or being brought up */
static int kbd_appear_pending;    /* show it once the applet reports Initialized */
/* kbd_mask: combo buttons hidden from the game until released */
static SwkbdInline kbd;
static uint16_t kbd_sent[256];    /* UTF-16 already typed into the game */
static int kbd_sent_len;
static struct { unsigned short vk, ch; } kbd_queue[512];  /* vk != 0: that key, else the character ch */
static int kbd_queue_len;
static u64 kbd_shown_tick;
static Thread kbd_full_thread;

/* pad stays neutral until every button is released: the A or B that closes the keyboard
 * would also close the game's text box */
static volatile int kbd_pad_hold;

static void kbd_push( unsigned short vk, unsigned short ch )
{
    if (kbd_queue_len < (int)(sizeof(kbd_queue) / sizeof(kbd_queue[0])))
    {
        kbd_queue[kbd_queue_len].vk = vk;
        kbd_queue[kbd_queue_len].ch = ch;
        kbd_queue_len++;
    }
}

/* max in UTF-16 units */
static int kbd_utf16( const char *s, uint16_t *out, int max )
{
    const unsigned char *p = (const unsigned char *)s;
    int n = 0;
    while (*p && n < max)
    {
        uint32_t c = *p++;
        int extra = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
        if (extra) c &= 0x3f >> extra;
        while (extra-- && (*p & 0xc0) == 0x80) c = (c << 6) | (*p++ & 0x3f);
        if (c >= 0x10000 && n + 1 < max)
        {
            c -= 0x10000;
            out[n++] = 0xd800 | (c >> 10);
            out[n++] = 0xdc00 | (c & 0x3ff);
        }
        else if (c < 0x10000) out[n++] = (uint16_t)c;
    }
    return n;
}

/* needs lock. Types the difference between what the game has and str */
static void kbd_sync( const char *str )
{
    uint16_t now[256];
    int len = kbd_utf16( str ? str : "", now, 256 ), same = 0, i;

    while (same < len && same < kbd_sent_len && now[same] == kbd_sent[same]) same++;
    for (i = same; i < kbd_sent_len; i++) kbd_push( 0x08, 0 );  /* VK_BACK */
    for (i = same; i < len; i++) kbd_push( 0, now[i] );
    memcpy( kbd_sent, now, len * sizeof(now[0]) );
    kbd_sent_len = len;
}

/* called from swkbdInlineUpdate, lock held */
static void kbd_changed( const char *str, SwkbdChangedStringArg *arg )
{
    (void)arg;
    kbd_sync( str );
}

static void kbd_entered( const char *str, SwkbdDecidedEnterArg *arg )
{
    (void)arg;
    kbd_sync( str );
    kbd_push( 0x0d, 0 );  /* VK_RETURN */
    kbd_visible = 0;
    fprintf( stderr, "horizon keyboard: OK (%d characters)\n", kbd_sent_len );
}

static void kbd_cancelled( void )
{
    kbd_visible = 0;
    fprintf( stderr, "horizon keyboard: cancelled\n" );
}

static void kbd_full_main( void *arg )
{
    SwkbdConfig cfg;
    char out[256] = "";
    Result rc;

    (void)arg;
    rc = swkbdCreate( &cfg, 0 );
    if (R_SUCCEEDED( rc ))
    {
        swkbdConfigMakePresetDefault( &cfg );
        rc = swkbdShow( &cfg, out, sizeof(out) );
        swkbdClose( &cfg );
    }
    fprintf( stderr, "horizon keyboard: full-screen keyboard rc=0x%x\n", rc );
    pthread_mutex_lock( &lock );
    touch_mute = 1;
    kbd_pad_hold = 1;
    if (R_SUCCEEDED( rc ))
    {
        kbd_sent_len = 0;  /* the full keyboard starts empty: type all of it */
        kbd_sync( out );
        kbd_push( 0x0d, 0 );
        fprintf( stderr, "horizon keyboard: full-screen OK, %d characters sent\n", kbd_sent_len );
    }
    kbd_sent_len = 0;
    pthread_mutex_unlock( &lock );
    kbd_full_busy = 0;
}

/* needs lock. Own thread, it blocks until OK or cancel */
static void kbd_full_start( void )
{
    static int created;

    if (kbd_full_busy) return;
    if (created)  /* the last run's thread has ended */
    {
        threadWaitForExit( &kbd_full_thread );
        threadClose( &kbd_full_thread );
        created = 0;
    }
    kbd_full_busy = 1;
    if (R_FAILED( threadCreate( &kbd_full_thread, kbd_full_main, NULL, NULL, 0x10000, 0x2c, -2 ) ))
    {
        kbd_full_busy = 0;
        fprintf( stderr, "horizon keyboard: no thread for the full-screen keyboard\n" );
        return;
    }
    if (R_FAILED( threadStart( &kbd_full_thread ) ))
    {
        threadClose( &kbd_full_thread );
        kbd_full_busy = 0;
        fprintf( stderr, "horizon keyboard: the full-screen keyboard's thread did not start\n" );
        return;
    }
    created = 1;
}

/* needs lock */
static void kbd_toggle( void )
{
    Result rc;

    /* The inline keyboard needs the process to fetch and draw its image, which nothing here does.
     * So full-screen is the default, HZ_KBD_INLINE=1 still tries the inline one. */
    if (kbd_mode == KBD_NONE && !(getenv( "HZ_KBD_INLINE" ) && *getenv( "HZ_KBD_INLINE" ) == '1'))
    {
        fprintf( stderr, "horizon keyboard: the full-screen keyboard\n" );
        kbd_mode = KBD_FULL;
    }
    if (kbd_mode == KBD_NONE)
    {
        memset( &kbd, 0, sizeof(kbd) );
        rc = swkbdInlineCreate( &kbd );
        if (R_SUCCEEDED( rc ))
        {
            rc = swkbdInlineLaunch( &kbd );
            if (R_FAILED( rc )) swkbdInlineClose( &kbd );
            else
            {
                /* libnx: must be set after swkbdInlineLaunch */
                swkbdInlineSetChangedStringCallback( &kbd, kbd_changed );
                swkbdInlineSetDecidedEnterCallback( &kbd, kbd_entered );
                swkbdInlineSetDecidedCancelCallback( &kbd, kbd_cancelled );
            }
        }
        fprintf( stderr, "horizon keyboard: inline keyboard rc=0x%x (applet type %d)%s\n", rc, (int)appletGetAppletType(),
                 R_SUCCEEDED( rc ) ? "" : ": the full-screen one instead" );
        kbd_mode = R_SUCCEEDED( rc ) ? KBD_INLINE : KBD_FULL;
    }
    if (kbd_mode == KBD_FULL)
    {
        kbd_full_start();
        return;
    }
    if (kbd_visible)
    {
        swkbdInlineDisappear( &kbd );
        kbd_visible = kbd_appear_pending = 0;
        fprintf( stderr, "horizon keyboard: hidden (combo)\n" );
    }
    else
    {
        kbd_visible = kbd_appear_pending = 1;
        kbd_shown_tick = armGetSystemTick();
        fprintf( stderr, "horizon keyboard: shown (combo)\n" );
    }
}

/* needs lock, every input poll */
static void kbd_poll( u64 held )
{
    static int combo_was_down;
    int combo = (held & KBD_COMBO) == KBD_COMBO;

    if (combo && !combo_was_down)
    {
        kbd_mask = KBD_COMBO;
        kbd_toggle();
    }
    combo_was_down = combo;
    if (kbd_mask && !(held & kbd_mask)) kbd_mask = 0;
    if (kbd_pad_hold && !kbd_full_busy && !held) kbd_pad_hold = 0;
    if (kbd_mode == KBD_INLINE)
    {
        SwkbdState st = SwkbdState_Inactive;
        Result rc = swkbdInlineUpdate( &kbd, &st );
        if (R_FAILED( rc ))
        {
            fprintf( stderr, "horizon keyboard: update rc=0x%x: the full-screen keyboard from now on\n", rc );
            swkbdInlineClose( &kbd );
            kbd_mode = KBD_FULL;
            kbd_visible = kbd_appear_pending = 0;
            return;
        }
        {
            static int last_st = -1;
            if ((int)st != last_st)
            {
                fprintf( stderr, "horizon keyboard: inline state %d -> %d\n", last_st, (int)st );
                last_st = (int)st;
            }
        }
        if (kbd_appear_pending && st == SwkbdState_Initialized)
        {
            SwkbdAppearArg arg;
            swkbdInlineMakeAppearArg( &arg, SwkbdType_Normal );
            swkbdInlineAppearArgSetStringLenMax( &arg, 255 );
            kbd_sent_len = 0;  /* new text: what the game had before is the game's */
            swkbdInlineSetInputText( &kbd, "" );
            swkbdInlineAppear( &kbd, &arg );
            kbd_appear_pending = 0;
            fprintf( stderr, "horizon keyboard: appear sent\n" );
        }
        /* not Shown within 2 s: give up on the inline applet, use the full-screen one */
        if (kbd_visible && st != SwkbdState_Shown && armTicksToNs( armGetSystemTick() - kbd_shown_tick ) > 2000000000ULL)
        {
            fprintf( stderr, "horizon keyboard: inline not shown after 2 s (state %d): the full-screen one from now on\n", (int)st );
            swkbdInlineClose( &kbd );
            kbd_mode = KBD_FULL;
            kbd_visible = kbd_appear_pending = 0;
            kbd_full_start();
        }
    }
}

/* hide the pad while the keyboard is up, and the combo until released */
static int kbd_hides_pad( void )
{
    return kbd_visible || kbd_full_busy || kbd_pad_hold;
}

/* One key event per call: vks[0] != 0 is a key, else chars[0] is a character. *up: 0 press, 1 release.
 * Spaced in time, games that poll the keyboard once a frame miss short presses. 50 ms was too short for NieR. */
int horizon_input_text( unsigned short *vks, unsigned short *chars, int *up )
{
    static int key_down;
    static u64 next_tick;
    u64 now = armGetSystemTick();
    int n = 0;

    pthread_mutex_lock( &lock );
    if (kbd_queue_len && now >= next_tick)
    {
        vks[0] = kbd_queue[0].vk;
        chars[0] = kbd_queue[0].ch;
        *up = key_down;
        n = 1;
        if (key_down)
        {
            memmove( kbd_queue, kbd_queue + 1, (kbd_queue_len - 1) * sizeof(kbd_queue[0]) );
            kbd_queue_len--;
            key_down = 0;
            next_tick = now + armNsToTicks( 60000000 );
        }
        else
        {
            key_down = 1;
            next_tick = now + armNsToTicks( 100000000 );
        }
    }
    pthread_mutex_unlock( &lock );
    return n;
}

/* The pad as a keyboard, while no game reads the controller itself.
 * L3, ZR and the right stick are the mouse: horizon_input_poll. */
static const struct { u64 button; unsigned short vk; int repeat; } key_map[] =
{
    { HidNpadButton_A, 0x0d, 0 },       /* VK_RETURN */
    { HidNpadButton_B, 0x1b, 0 },       /* VK_ESCAPE */
    { HidNpadButton_X, 0x20, 0 },       /* VK_SPACE */
    { HidNpadButton_Y, 0x08, 0 },       /* VK_BACK */
    { HidNpadButton_Up, 0x26, 0 },      /* VK_UP */
    { HidNpadButton_Down, 0x28, 0 },    /* VK_DOWN */
    { HidNpadButton_Left, 0x25, 0 },    /* VK_LEFT */
    { HidNpadButton_Right, 0x27, 0 },   /* VK_RIGHT */
    { HidNpadButton_L, 0x10, 0 },       /* VK_SHIFT */
    { HidNpadButton_R, 0x11, 0 },       /* VK_CONTROL */
    { HidNpadButton_ZL, 0x12, 0 },      /* VK_MENU */
    { HidNpadButton_Plus, 0x09, 0 },    /* VK_TAB */
    { HidNpadButton_Minus, 0x70, 0 },   /* VK_F1 */
};

/* call after horizon_input_poll. downs: 1 press, 0 release, no repeats. *wheel in notches, + up */
int horizon_input_keys( unsigned short *vks, int *downs, int max, int *wheel )
{
    static u64 last_held, repeat_tick;
    u64 now = armGetSystemTick(), held, changed;
    int n = 0;
    unsigned int i;

    pthread_mutex_lock( &lock );
    held = pad_held;
    changed = held ^ last_held;
    for (i = 0; i < sizeof(key_map) / sizeof(key_map[0]) && n < max; i++)
    {
        if (!(changed & key_map[i].button)) continue;
        vks[n] = key_map[i].vk;
        downs[n++] = !!(held & key_map[i].button);
    }
    if (changed) repeat_tick = now + armNsToTicks( 400000000ULL );
    else if (held && now >= repeat_tick)
    {
        for (i = 0; i < sizeof(key_map) / sizeof(key_map[0]) && n < max; i++)
        {
            if (!key_map[i].repeat || !(held & key_map[i].button)) continue;
            vks[n] = key_map[i].vk;
            downs[n++] = 1;
        }
        repeat_tick = now + armNsToTicks( 50000000ULL );
    }
    last_held = held;
    *wheel = wheel_steps;
    wheel_steps = 0;
    pthread_mutex_unlock( &lock );
    return n;
}

/* Player 1 is the console pad, the first poll claims it. Buttons by position like SDL3 and Steam Input.
 * ZL/ZR are digital, so triggers are 0 or 255. No rumble. */
typedef struct { uint32_t packet; uint16_t buttons; uint8_t lt, rt; int16_t lx, ly, rx, ry; } xinput_state;  /* = XINPUT_STATE */
_Static_assert( sizeof(xinput_state) == 16, "XINPUT_STATE layout" );

static const struct { u64 npad; uint16_t xi; } xinput_buttons[] =
{
    { HidNpadButton_Up,     0x0001 },  /* DPAD_UP */
    { HidNpadButton_Down,   0x0002 },  /* DPAD_DOWN */
    { HidNpadButton_Left,   0x0004 },  /* DPAD_LEFT */
    { HidNpadButton_Right,  0x0008 },  /* DPAD_RIGHT */
    { HidNpadButton_Plus,   0x0010 },  /* START */
    { HidNpadButton_Minus,  0x0020 },  /* BACK */
    { HidNpadButton_StickL, 0x0040 },  /* LEFT_THUMB */
    { HidNpadButton_StickR, 0x0080 },  /* RIGHT_THUMB */
    { HidNpadButton_L,      0x0100 },  /* LEFT_SHOULDER */
    { HidNpadButton_R,      0x0200 },  /* RIGHT_SHOULDER */
    { HidNpadButton_B,      0x1000 },  /* A */
    { HidNpadButton_A,      0x2000 },  /* B */
    { HidNpadButton_Y,      0x4000 },  /* X */
    { HidNpadButton_X,      0x8000 },  /* Y */
};

static int16_t xinput_axis( s32 v )
{
    return v > 32767 ? 32767 : v < -32768 ? -32768 : v;
}

/* unix call 0, args = XINPUT_STATE * */
static int32_t xinput_get_state( void *args )
{
    static xinput_state last;
    xinput_state cur;
    HidAnalogStickState ls, rs;
    u64 held;
    unsigned int i;

    pthread_mutex_lock( &lock );
    input_init_locked();
    if (!pad_claimed) fprintf( stderr, "horizon input: a game polls XInput: the pad is its controller now\n" );
    pad_claimed = 1;
    padUpdate( &pad );
    if (!padIsConnected( &pad ))
    {
        pthread_mutex_unlock( &lock );
        return (int32_t)0xc000009d;  /* STATUS_DEVICE_NOT_CONNECTED */
    }
    kbd_poll( padGetButtons( &pad ) );  /* check the combo here too, the game must not get it */
    held = padGetButtons( &pad ) & ~kbd_mask;
    ls = padGetStickPos( &pad, 0 );
    rs = padGetStickPos( &pad, 1 );
    if (kbd_hides_pad())  /* the keyboard has the pad: neutral one for the game */
    {
        held = 0;
        memset( &ls, 0, sizeof(ls) );
        memset( &rs, 0, sizeof(rs) );
    }
    memset( &cur, 0, sizeof(cur) );
    for (i = 0; i < sizeof(xinput_buttons) / sizeof(xinput_buttons[0]); i++)
        if (held & xinput_buttons[i].npad) cur.buttons |= xinput_buttons[i].xi;
    cur.lt = (held & HidNpadButton_ZL) ? 255 : 0;
    cur.rt = (held & HidNpadButton_ZR) ? 255 : 0;
    cur.lx = xinput_axis( ls.x );
    cur.ly = xinput_axis( ls.y );  /* up is positive */
    cur.rx = xinput_axis( rs.x );
    cur.ry = xinput_axis( rs.y );
    cur.packet = last.packet;
    if (memcmp( &cur, &last, sizeof(cur) )) cur.packet++;
    last = cur;
    /* log every 5 s how often the game polls and what it got */
    {
        static u64 window_start;
        static unsigned int polls;
        static uint16_t buttons_seen;
        u64 now = armTicksToNs( armGetSystemTick() );
        polls++;
        buttons_seen |= cur.buttons;
        if (!window_start) window_start = now;
        else if (now - window_start >= 5000000000ull)
        {
            fprintf( stderr, "horizon input: XInput %u polls in 5 s, buttons seen %#x, packet %u\n",
                     polls, buttons_seen, cur.packet );
            window_start = now;
            polls = 0;
            buttons_seen = 0;
        }
    }
    pthread_mutex_unlock( &lock );
    memcpy( args, &cur, sizeof(cur) );
    return 0;
}

/* for ntdll's hidpad.c: fills an XINPUT_STATE, 0 when connected */
int horizon_pad_xinput( void *state )
{
    return xinput_get_state( state );
}

static const void *const xinput_funcs[] = { (const void *)xinput_get_state };
static const hz_dl_sym xinput_syms[] =
{
    { "__wine_unix_call_funcs", (void *)xinput_funcs },
    { "__wine_unix_call_wow64_funcs", (void *)xinput_funcs },  /* no pointers in XINPUT_STATE */
    { NULL, NULL }
};

/* ntdll finds it by basename. xinput9_1_0 forwards to xinput1_4 */
static void __attribute__((constructor)) register_xinput( void )
{
    static const char *const names[] = { "xinput1_1.so", "xinput1_2.so", "xinput1_3.so", "xinput1_4.so", "xinputuap.so" };
    unsigned int i;

    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (hz_dl_register( names[i], xinput_syms )) fprintf( stderr, "horizon input: hz_dl_register %s failed\n", names[i] );
}
