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
