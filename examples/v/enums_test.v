enum Mode {
    idle = 4
    running
    stopped = 9
}

enum BufferMode {
    full = C._IOFBF
    line = C._IOLBF
    none = C._IONBF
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

fn test_c_enum_values() {
    assert int(BufferMode.full) == C._IOFBF
    assert int(BufferMode.line) == C._IOLBF
    assert int(BufferMode.none) == C._IONBF
}
