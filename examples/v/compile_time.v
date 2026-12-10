@[params]
struct Greeting {
	message string = 'Hello from V'
}

@[if trace ?]
fn trace(message string) {
	println(message)
}

@[markused]
fn greet(options Greeting) {
	trace('greet called')
	println(options.message)
}

fn main() {
	greet()
	$if trace ? {
		greet(message: 'Tracing is enabled')
	}
}
