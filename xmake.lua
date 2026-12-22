add_rules("mode.releasedbg")

target("DyingActorStateFix")
    add_rules("commonlibf4.plugin", {
        author = "SOLO",
        description = "Force-clean furniture/idle/dialogue state on Actor::KillImpl to fix stuck dying actors in furniture/idle animations"
    })
    add_deps("commonlibf4")
    add_files("src/**.cpp")
    add_defines("NOMINMAX", "WIN32_LEAN_AND_MEAN")
