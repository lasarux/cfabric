enum Mode {
    idle = 4
    running
    stopped = 9
}

@[params]
struct Settings {
    mode Mode
    fallback Mode = .stopped
}

fn mode_value(mode Mode) int {
    return match mode {
        .idle { 10 }
        .running { 20 }
        .stopped { 30 }
    }
}

fn configured(settings Settings) Mode {
    return settings.mode
}

fn test_enum_values() {
    assert int(Mode.idle) == 4 && int(Mode.running) == 5
    assert configured() == .idle
    assert configured(mode: .running) == Mode.running
    assert Settings{}.fallback == .stopped
    assert mode_value(.running) == 20
    assert mode_value(unsafe { Mode(9) }) == 30
}
