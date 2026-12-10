struct Result {
    count int
}

type Program = fn (args []string) Result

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
