/* vktest.exe: first Vulkan test of the Horizon display driver (x86-64, runs under FEX).
 *
 * vulkan-1.dll -> winevulkan -> win32u -> OunceVK, presenting to a VK_KHR_win32_surface (the driver
 * makes it a VK_NN_vi_surface). A full-screen window; for about 10 seconds every frame is cleared to a
 * color that cycles through the hues (vkCmdClearColorImage
 * on the swapchain image, no shaders). Every step goes to stdout (wine.log).
 *
 *   x86_64-w64-mingw32-clang -O2 -Wall -nostdlib -e entry -I<vulkan headers> -o vktest.exe vktest.c
 *       -luser32 -lkernel32
 *
 * Run it: put "/steamgrator/wine/vktest.exe" as the first line of sdmc:/steamgrator/wine/run.txt. */
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <vulkan/vulkan.h>

static HANDLE out;

static void put( const char *s )
{
    DWORD n;
    WriteFile( out, s, lstrlenA( s ), &n, NULL );
}

static void put_i( long long v )
{
    char b[24];
    int i = 23, neg = v < 0;
    unsigned long long u = neg ? -(unsigned long long)v : (unsigned long long)v;
    b[i] = 0;
    do b[--i] = '0' + u % 10; while (u /= 10);
    if (neg) b[--i] = '-';
    put( b + i );
}

static void fail( const char *what, VkResult res )
{
    put( "vktest: FAIL " ); put( what ); put( " " ); put_i( res ); put( "\n" );
    ExitProcess( 1 );
}

#define CHECK(call) do { VkResult r_ = (call); if (r_) fail( #call, r_ ); } while (0)

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance instance;
static VkDevice device;

#define IFN(name) static PFN_##name name
IFN(vkCreateInstance); IFN(vkEnumeratePhysicalDevices); IFN(vkGetPhysicalDeviceProperties);
IFN(vkGetPhysicalDeviceQueueFamilyProperties); IFN(vkGetPhysicalDeviceSurfaceSupportKHR);
IFN(vkGetPhysicalDeviceSurfaceCapabilitiesKHR); IFN(vkGetPhysicalDeviceSurfaceFormatsKHR);
IFN(vkCreateWin32SurfaceKHR); IFN(vkCreateDevice); IFN(vkGetDeviceProcAddr); IFN(vkDestroySurfaceKHR);
IFN(vkDestroyInstance);
IFN(vkGetDeviceQueue); IFN(vkCreateSwapchainKHR); IFN(vkGetSwapchainImagesKHR); IFN(vkAcquireNextImageKHR);
IFN(vkQueuePresentKHR); IFN(vkCreateCommandPool); IFN(vkAllocateCommandBuffers); IFN(vkBeginCommandBuffer);
IFN(vkEndCommandBuffer); IFN(vkCmdPipelineBarrier); IFN(vkCmdClearColorImage); IFN(vkQueueSubmit);
IFN(vkCreateSemaphore); IFN(vkCreateFence); IFN(vkWaitForFences); IFN(vkResetFences);
IFN(vkResetCommandBuffer); IFN(vkDeviceWaitIdle); IFN(vkDestroySwapchainKHR); IFN(vkDestroyDevice);
IFN(vkDestroySemaphore); IFN(vkDestroyFence); IFN(vkDestroyCommandPool);

static void hue( float h, VkClearColorValue *c )
{
    float r, g, b, x;
    int i;
    h *= 6.0f;
    i = (int)h;
    x = h - i;
    switch (i % 6)
    {
    case 0: r = 1; g = x; b = 0; break;
    case 1: r = 1 - x; g = 1; b = 0; break;
    case 2: r = 0; g = 1; b = x; break;
    case 3: r = 0; g = 1 - x; b = 1; break;
    case 4: r = x; g = 0; b = 1; break;
    default: r = 1; g = 0; b = 1 - x; break;
    }
    c->float32[0] = r; c->float32[1] = g; c->float32[2] = b; c->float32[3] = 1;
}

static void barrier( VkCommandBuffer cb, VkImage image, VkImageLayout from, VkImageLayout to,
                     VkAccessFlags src_access, VkAccessFlags dst_access )
{
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier( cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                          0, NULL, 0, NULL, 1, &b );
}

void entry(void)
{
    static const char *instance_exts[] = { "VK_KHR_surface", "VK_KHR_win32_surface" };
    static const char *device_exts[] = { "VK_KHR_swapchain" };
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    VkWin32SurfaceCreateInfoKHR sci = { VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR };
    VkPhysicalDevice gpus[4];
    VkPhysicalDeviceProperties props;
    VkQueueFamilyProperties families[16];
    VkSurfaceCapabilitiesKHR caps;
    VkSurfaceFormatKHR formats[32];
    VkSwapchainCreateInfoKHR swci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    VkImage images[8];
    VkCommandBuffer cbs[8];
    VkSemaphore acquired, rendered;
    VkFence fence;
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    VkQueue queue;
    WNDCLASSW wc = { 0 };
    HMODULE vk;
    HWND hwnd;
    MSG msg;
    uint32_t count, family = ~0u, i, nimages, nformats;
    ULONGLONG start, now;
    unsigned frames = 0;
    int w, h;

    out = GetStdHandle( STD_OUTPUT_HANDLE );
    put( "vktest: start\n" );

    w = GetSystemMetrics( SM_CXSCREEN );
    h = GetSystemMetrics( SM_CYSCREEN );
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW( NULL );
    wc.lpszClassName = L"vktest";
    RegisterClassW( &wc );
    hwnd = CreateWindowExW( 0, L"vktest", L"vktest", WS_POPUP | WS_VISIBLE, 0, 0, w, h, NULL, NULL,
                            wc.hInstance, NULL );
    put( "vktest: window " ); put_i( w ); put( "x" ); put_i( h ); put( hwnd ? " ok\n" : " FAILED\n" );
    if (!hwnd) ExitProcess( 1 );

    if (!(vk = LoadLibraryA( "vulkan-1.dll" )))
    {
        put( "vktest: FAIL LoadLibrary vulkan-1.dll, err " ); put_i( GetLastError() ); put( "\n" );
        ExitProcess( 1 );
    }
    gipa = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress( vk, "vkGetInstanceProcAddr" );
#define LOAD_G(name) name = (PFN_##name)gipa( NULL, #name )
    LOAD_G(vkCreateInstance);

    app.pApplicationName = "vktest";
    app.apiVersion = VK_API_VERSION_1_1;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = instance_exts;
    CHECK( vkCreateInstance( &ici, NULL, &instance ) );
    put( "vktest: instance ok\n" );

#define LOAD_I(name) if (!(name = (PFN_##name)gipa( instance, #name ))) fail( "no " #name, 0 )
    LOAD_I(vkEnumeratePhysicalDevices); LOAD_I(vkGetPhysicalDeviceProperties);
    LOAD_I(vkGetPhysicalDeviceQueueFamilyProperties); LOAD_I(vkGetPhysicalDeviceSurfaceSupportKHR);
    LOAD_I(vkGetPhysicalDeviceSurfaceCapabilitiesKHR); LOAD_I(vkGetPhysicalDeviceSurfaceFormatsKHR);
    LOAD_I(vkCreateWin32SurfaceKHR); LOAD_I(vkCreateDevice); LOAD_I(vkGetDeviceProcAddr);
    LOAD_I(vkDestroySurfaceKHR); LOAD_I(vkDestroyInstance);

    count = 4;
    CHECK( vkEnumeratePhysicalDevices( instance, &count, gpus ) );
    if (!count) fail( "no physical device", 0 );
    vkGetPhysicalDeviceProperties( gpus[0], &props );
    put( "vktest: gpu " ); put( props.deviceName ); put( ", api " );
    put_i( VK_API_VERSION_MAJOR( props.apiVersion ) ); put( "." ); put_i( VK_API_VERSION_MINOR( props.apiVersion ) );
    put( "\n" );

    sci.hinstance = wc.hInstance;
    sci.hwnd = hwnd;
    CHECK( vkCreateWin32SurfaceKHR( instance, &sci, NULL, &surface ) );
    put( "vktest: surface ok\n" );

    count = 16;
    vkGetPhysicalDeviceQueueFamilyProperties( gpus[0], &count, families );
    for (i = 0; i < count; i++)
    {
        VkBool32 present = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR( gpus[0], i, surface, &present );
        if ((families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) { family = i; break; }
    }
    if (family == ~0u) fail( "no graphics+present queue", 0 );

    {
        float prio = 1.0f;
        VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
        VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
        qci.queueFamilyIndex = family;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = 1;
        dci.ppEnabledExtensionNames = device_exts;
        CHECK( vkCreateDevice( gpus[0], &dci, NULL, &device ) );
    }
    put( "vktest: device ok, queue family " ); put_i( family ); put( "\n" );

#define LOAD_D(name) if (!(name = (PFN_##name)vkGetDeviceProcAddr( device, #name ))) fail( "no " #name, 0 )
    LOAD_D(vkGetDeviceQueue); LOAD_D(vkCreateSwapchainKHR); LOAD_D(vkGetSwapchainImagesKHR);
    LOAD_D(vkAcquireNextImageKHR); LOAD_D(vkQueuePresentKHR); LOAD_D(vkCreateCommandPool);
    LOAD_D(vkAllocateCommandBuffers); LOAD_D(vkBeginCommandBuffer); LOAD_D(vkEndCommandBuffer);
    LOAD_D(vkCmdPipelineBarrier); LOAD_D(vkCmdClearColorImage); LOAD_D(vkQueueSubmit);
    LOAD_D(vkCreateSemaphore); LOAD_D(vkCreateFence); LOAD_D(vkWaitForFences); LOAD_D(vkResetFences);
    LOAD_D(vkResetCommandBuffer); LOAD_D(vkDeviceWaitIdle); LOAD_D(vkDestroySwapchainKHR);
    LOAD_D(vkDestroyDevice); LOAD_D(vkDestroySemaphore); LOAD_D(vkDestroyFence); LOAD_D(vkDestroyCommandPool);
    vkGetDeviceQueue( device, family, 0, &queue );

    CHECK( vkGetPhysicalDeviceSurfaceCapabilitiesKHR( gpus[0], surface, &caps ) );
    nformats = 32;
    CHECK( vkGetPhysicalDeviceSurfaceFormatsKHR( gpus[0], surface, &nformats, formats ) );
    put( "vktest: surface " ); put_i( caps.currentExtent.width ); put( "x" ); put_i( caps.currentExtent.height );
    put( ", images " ); put_i( caps.minImageCount ); put( "-" ); put_i( caps.maxImageCount );
    put( ", format " ); put_i( formats[0].format ); put( ", usage " ); put_i( caps.supportedUsageFlags ); put( "\n" );
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) fail( "swapchain cannot be a transfer dst", 0 );

    swci.surface = surface;
    swci.minImageCount = caps.minImageCount < 2 ? 2 : caps.minImageCount;
    if (caps.maxImageCount && swci.minImageCount > caps.maxImageCount) swci.minImageCount = caps.maxImageCount;
    swci.imageFormat = formats[0].format;
    swci.imageColorSpace = formats[0].colorSpace;
    swci.imageExtent = caps.currentExtent.width == 0xffffffff ? (VkExtent2D){ w, h } : caps.currentExtent;
    swci.imageArrayLayers = 1;
    swci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    swci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    swci.preTransform = caps.currentTransform;
    swci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    swci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    swci.clipped = VK_TRUE;
    CHECK( vkCreateSwapchainKHR( device, &swci, NULL, &swapchain ) );
    nimages = 8;
    CHECK( vkGetSwapchainImagesKHR( device, swapchain, &nimages, images ) );
    put( "vktest: swapchain ok, " ); put_i( nimages ); put( " images\n" );

    {
        VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        VkSemaphoreCreateInfo semci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        VkCommandPool pool;
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = family;
        CHECK( vkCreateCommandPool( device, &pci, NULL, &pool ) );
        cai.commandPool = pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = nimages;
        CHECK( vkAllocateCommandBuffers( device, &cai, cbs ) );
        CHECK( vkCreateSemaphore( device, &semci, NULL, &acquired ) );
        CHECK( vkCreateSemaphore( device, &semci, NULL, &rendered ) );
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        CHECK( vkCreateFence( device, &fci, NULL, &fence ) );

        start = GetTickCount64();
        for (;;)
        {
            VkCommandBufferBeginInfo cbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
            VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
            VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
            VkClearColorValue color, white = { { 1, 1, 1, 1 } };
            VkCommandBuffer cb;
            uint32_t index;
            VkResult res;

            while (PeekMessageW( &msg, NULL, 0, 0, PM_REMOVE )) DispatchMessageW( &msg );
            now = GetTickCount64();
            if (now - start >= 10000) break;

            CHECK( vkWaitForFences( device, 1, &fence, VK_TRUE, UINT64_MAX ) );
            CHECK( vkResetFences( device, 1, &fence ) );
            res = vkAcquireNextImageKHR( device, swapchain, UINT64_MAX, acquired, VK_NULL_HANDLE, &index );
            if (res && res != VK_SUBOPTIMAL_KHR) fail( "vkAcquireNextImageKHR", res );

            cb = cbs[index];
            CHECK( vkResetCommandBuffer( cb, 0 ) );
            CHECK( vkBeginCommandBuffer( cb, &cbi ) );
            barrier( cb, images[index], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     0, VK_ACCESS_TRANSFER_WRITE_BIT );
            hue( (float)((now - start) % 4000) / 4000.0f, &color );
            vkCmdClearColorImage( cb, images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range );
            (void)white;
            barrier( cb, images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                     VK_ACCESS_TRANSFER_WRITE_BIT, 0 );
            CHECK( vkEndCommandBuffer( cb ) );

            si.waitSemaphoreCount = 1;
            si.pWaitSemaphores = &acquired;
            si.pWaitDstStageMask = &stage;
            si.commandBufferCount = 1;
            si.pCommandBuffers = &cb;
            si.signalSemaphoreCount = 1;
            si.pSignalSemaphores = &rendered;
            CHECK( vkQueueSubmit( queue, 1, &si, fence ) );

            pi.waitSemaphoreCount = 1;
            pi.pWaitSemaphores = &rendered;
            pi.swapchainCount = 1;
            pi.pSwapchains = &swapchain;
            pi.pImageIndices = &index;
            res = vkQueuePresentKHR( queue, &pi );
            if (res && res != VK_SUBOPTIMAL_KHR) fail( "vkQueuePresentKHR", res );
            if (!frames++) put( "vktest: first frame presented\n" );
        }
        now = GetTickCount64();
        put( "vktest: " ); put_i( frames ); put( " frames in " ); put_i( now - start ); put( " ms\n" );

        vkDeviceWaitIdle( device );
        vkDestroyFence( device, fence, NULL );
        vkDestroySemaphore( device, acquired, NULL );
        vkDestroySemaphore( device, rendered, NULL );
        vkDestroyCommandPool( device, pool, NULL );
    }
    vkDestroySwapchainKHR( device, swapchain, NULL );
    vkDestroyDevice( device, NULL );
    vkDestroySurfaceKHR( instance, surface, NULL );
    vkDestroyInstance( instance, NULL );
    DestroyWindow( hwnd );
    put( "vktest DONE\n" );
    ExitProcess( 0 );
}
