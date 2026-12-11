enum Mode {
    idle = 4
    running
    stopped = 9
}

struct ModeStyle {
	mode ?Mode
}

fn test_optional_shorthand_enum() {
	empty := ModeStyle{}
	assert empty.mode == none
	style := ModeStyle{...empty, mode: .running}
	assert (style.mode or { panic('missing mode') }) == Mode.running
}

enum BufferMode {
    full = C._IOFBF
    line = C._IOLBF
    none = C._IONBF
}

enum ScanState as u16 {
    cell = 65534
    newline
}

const scan_states = [ScanState.cell, .newline]!

enum WideState as i64 {
    first = -2147483649
    second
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

fn test_enum_backing_type() {
    assert sizeof(ScanState) == 2 && u16(ScanState.newline) == 65535
    assert sizeof(WideState) == 8 && i64(WideState.second) == i64(-2147483648)
    assert scan_states[1] == .newline && ScanState.cell in scan_states
    local := [ScanState.newline, .cell]
    assert local[1] == .cell
    state := ScanState.newline
    count := match state {
        .cell { 1 }
        .newline { 2 }
    }
    assert count == 2
}

fn test_checked_enum_conversions() {
	assert (Mode.from(i64(5)) or { panic(err.msg()) }) == Mode.running
	assert (Mode.from('stopped') or { panic(err.msg()) }) == Mode.stopped
	assert (Mode.from_string('idle') or { panic('missing mode') }) == Mode.idle
	assert Mode.from_string('Idle') == none
	assert (WideState.from(i64(-2147483649)) or { panic(err.msg()) }) == WideState.first
	too_large := i64(4294967301)
	assert (Mode.from(too_large) or {
		assert err.msg() == 'invalid value'
		Mode.idle
	}) == Mode.idle
}

struct ModeSlot {
mut:
    value Mode
}

fn test_shorthand_enum_assignment() {
    mut mode := Mode.idle
    mut scan := ScanState.cell
    mode, scan = .running, .newline
    assert mode == .running && scan == .newline

    mut slot := ModeSlot{}
    slot.value = .stopped
    assert slot.value == .stopped

    mut modes := [Mode.idle]
    modes[0] = .running
    assert modes[0] == .running
}

fn test_shorthand_enum_branch_values() {
    running := false
    mode := if running { Mode.running } else { .idle }
    assert mode == .idle
    next := match mode {
        .idle { Mode.running }
        else { .stopped }
    }
    assert next == .running
}

fn infer_mode(first bool, second bool, otherwise Mode) Mode {
    value := if first {
        .running
    } else if second {
        .stopped
    } else {
        otherwise
    }
    return value
}

fn test_infer_shorthand_enum_from_later_branch() {
    assert infer_mode(true, false, .idle) == .running
    assert infer_mode(false, true, .idle) == .stopped
    assert infer_mode(false, false, .idle) == .idle
    select_first := true
    wide := if select_first { .first } else { WideState.second }
    assert wide == WideState.first
}
@[flag]
enum Capabilities {
    read
    write = 3
    execute
    high = 31
}

@[deprecated: 'test legacy options']
struct LegacyOptions {
    capabilities Capabilities
}

fn test_flag_enum_masks() {
    assert u32(Capabilities.read) == u32(1)
    assert u32(Capabilities.write) == u32(8)
    assert u32(Capabilities.execute) == u32(16)
    assert u32(Capabilities.high) == u32(0x80000000)
    assert u32(LegacyOptions{}.capabilities) == 0
    selected := Capabilities.read | .write
    assert u32(selected) == 9
    assert selected & .write == .write
}

fn test_comptime_enum_values() {
    mut names := []string{}
    mut values := []Capabilities{}
    $for member in Capabilities.values {
        names << member.name
        values << member.value
    }
    assert names == ['read', 'write', 'execute', 'high']
    assert values[1] == Capabilities.write && values[3] == Capabilities.high
}

@[json_as_number]
enum DisplayMode {
    plain
    highlighted = 4 @[json: 'highlighted-mode'; custom]
}

fn enum_uses_number[T]() bool {
    $for attr in T.attributes {
        if attr.name == 'json_as_number' {
            return true
        }
    }
    return false
}

fn test_comptime_enum_member_attrs() {
    mut attributes := [][]string{}
    $for member in DisplayMode.values {
        attributes << member.attrs
    }
    assert attributes[0].len == 0
    assert attributes[1] == ["json: 'highlighted-mode'", 'custom']
    assert enum_uses_number[DisplayMode]()
    assert !enum_uses_number[Capabilities]()
}
