struct Result {
    count int
}

type Program = fn (args []string) Result

struct Control {
    labels []string
mut:
    selected int
}

struct App {
mut:
    changes int
}

type Change = fn (mut Control, mut App)

struct Launcher {
    start fn (mut App) = fn (mut _ App) {}
}

type AppHook = fn (mut App) int

struct Hook {
    call AppHook = fn (mut app App) int {
        app.changes++
        return app.changes
    }
}

struct WrappedHook {
    Hook
}

fn (wrapped WrappedHook) call(mut app App) int {
    return 40 + app.changes
}

fn skip_changes(mut app App) int {
    return app.changes
}

fn select_first(mut control Control, mut app App) {
    control.selected = control.labels.len - 1
    app.changes++
}

fn dispatch(change Change, mut control Control, mut app App) {
    change(mut control, mut app)
}

fn count_args(args []string) Result {
    return Result{count: args.len}
}

fn invoke(args []string, program Program) Result {
    return program(args)
}

fn apply(action fn (int) int, value int) int {
    return action(value)
}

fn test_callbacks() {
    args := ['desktop', 'help', 'version']
    assert invoke(args[1..], count_args).count == 2
    result := invoke(args[1..], fn (flags []string) Result {
        assert flags[0] == 'help'
        return Result{count: flags.len + 1}
    })
    assert result.count == 3
    assert apply(fn (i int) int { return i * 2 }, 21) == 42
}

fn test_mutable_callback_parameters() {
    mut control := Control{labels: ['File', 'Edit']}
    mut app := App{}
    dispatch(select_first, mut control, mut app)
    assert control.selected == 1 && app.changes == 1
    dispatch(fn (mut control Control, mut app App) {
        control.selected = 0
        app.changes++
    }, mut control, mut app)
    assert control.selected == 0 && app.changes == 2
    assert control.labels[1] == 'Edit'
}

fn test_callback_field_defaults() {
    mut app := App{}
    launcher := Launcher{}
    launcher.start(mut app)
    assert app.changes == 0

    first := Hook{}
    second := Hook{}
    override := Hook{call: skip_changes}
    assert first.call(mut app) == 1
    assert second.call(mut app) == 2
    assert override.call(mut app) == 2
    wrapped := WrappedHook{Hook: override}
    assert wrapped.call(mut app) == 42
}

fn test_indexed_callback_statement() {
	launchers := [Launcher{start: fn (mut app App) {
		app.changes = 42
	}}]
	mut app := App{}
	launchers[0].start(mut app)
	assert app.changes == 42
}
