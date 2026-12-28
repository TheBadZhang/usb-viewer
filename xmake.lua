-- usb-viewer: a USB topology and descriptor inspector whose UI is drawn by CUI.
--
-- CUI is a git submodule at third_party/cui (pinned to v1.6.0) and is built here as
-- a normal static xmake target; libusb still comes from xmake-repo.

add_rules("mode.debug", "mode.release")
set_languages("c11")

-- libusb is LGPL-2.1 and this sample links it statically so the demo binary is
-- self-contained; a distributed build should honor libusb's LGPL terms
-- (relinkable objects or a shared libusb). Silence the advisory only.
set_policy("check.target_package_licenses", false)

add_requires("libusb 1.0.30")

local CUI_DIR = "third_party/cui"

-- Compiler flags shared by CUI and the app. On MSVC this is also the entry
-- point rule for the window binary; on GCC/Clang it enables section GC.
rule("usbviewr.toolchain")
    on_config(function (target)
        local _, cc = target:tool("cc")
        if cc == "cl" then
            target:add("cflags", "/utf-8")
            target:add("cxflags", "/Gy", "/Gw")
            if target:is_binary() then
                target:add("ldflags", "/ENTRY:mainCRTStartup", {force = true})
                target:add("ldflags", "/OPT:REF", "/OPT:ICF")
            end
        else
            target:add("cflags", "-ffunction-sections", "-fdata-sections")
            if target:is_binary() then
                target:add("ldflags", target:is_plat("macosx") and "-Wl,-dead_strip" or "-Wl,--gc-sections")
            end
        end
    end)

-- CUI from the submodule, compiled as a static library target.
target("cui")
    set_kind("static")
    add_rules("usbviewr.toolchain")
    add_includedirs(path.join(CUI_DIR, "include"), {public = true})
    add_defines("_CRT_SECURE_NO_WARNINGS")

    add_files(path.join(CUI_DIR, "src/*.c"))
    -- CUI's optional Arabic shaping files are off by default, as in its CMake.
    remove_files(path.join(CUI_DIR, "src/cui_bidi.c"),
                 path.join(CUI_DIR, "src/cui_shape.c"))
    add_files(path.join(CUI_DIR, "src/render/cui_render_sw.c"),
              path.join(CUI_DIR, "src/render/cui_render_gl.c"),
              path.join(CUI_DIR, "src/platform/cui_app.c"),
              path.join(CUI_DIR, "src/platform/cui_dialogs.c"))

    if is_plat("windows") then
        add_files(path.join(CUI_DIR, "src/platform/cui_app_win32.c"),
                  path.join(CUI_DIR, "src/platform/cui_win32_composition.c"))
    elseif is_plat("macosx") then
        add_files(path.join(CUI_DIR, "src/platform/cui_app_cocoa.m"), {cxflags = "-fobjc-arc"})
    else
        add_files(path.join(CUI_DIR, "src/platform/cui_app_x11.c"))
    end

target("usb-viewer")
    set_kind("binary")
    add_rules("usbviewr.toolchain")
    add_deps("cui")
    add_files("src/*.c")
    add_packages("libusb")

    if is_plat("windows") then
        -- window subsystem instead of a console window
        add_rules("platform.windows.subsystem")
        set_values("windows.subsystem", "windows")
        -- Resource ID 1 is also what CUI's Win32 backend loads for the window icon.
        add_files("usb-viewer.rc")
        -- CUI's Win32/OpenGL layer, registry access, and the Windows device
        -- properties used for system names/driver/instance data.
        add_syslinks("user32", "gdi32", "opengl32", "shell32", "imm32", "dwmapi",
                     "comdlg32", "ole32", "advapi32", "setupapi", "cfgmgr32", "uuid")
    elseif is_plat("macosx") then
        add_frameworks("Cocoa", "QuartzCore", "OpenGL")
    else
        add_syslinks("X11", "dl", "pthread", "m")
    end

    -- Pack the shipped executable with UPX (release builds only). The hook is
    -- idempotent because xmake may run it again when nothing was relinked.
    after_build(function (target)
        if not is_mode("release") then
            return
        end

        local exe = target:targetfile()
        local data = io.readfile(exe, {encoding = "binary"})
        if data and data:find("UPX0", 1, true) and data:find("UPX1", 1, true) then
            return
        end

        import("lib.detect.find_program")
        local upx = find_program("upx")
        if not upx then
            cprint("${yellow}upx not found in PATH, skipping compression${clear}")
            return
        end

        local before = os.filesize(exe)
        -- Hide UPX's banner and never fail the build if it cannot pack the file.
        local nul = os.nuldev and os.nuldev() or nil
        local ok = os.execv(upx, {"--best", "--lzma", exe}, {try = true, stdout = nul, stderr = nul})
        local after = os.filesize(exe)
        if ok and before > 0 and after > 0 and after < before then
            cprint("${bright cyan}>> upx${clear} %s: %d -> %d bytes (%.1f%%)",
                   path.filename(exe), before, after, after * 100.0 / before)
        else
            cprint("${yellow}upx did not compress %s${clear}", path.filename(exe))
        end
    end)
