fn C.vtk_app_new() voidptr
fn C.vtk_app_free(app voidptr) bool
fn C.vtk_app_init(app voidptr, headless bool) bool
fn C.vtk_app_window(app voidptr, title &char, width i32, height i32) voidptr
fn C.vtk_label(parent voidptr, text &char) voidptr
fn C.vtk_app_step(app voidptr, timeout_ms i32) bool
fn C.vtk_app_copy_snapshot(app voidptr, buffer &char, capacity usize) usize

fn main() {
	app := C.vtk_app_new()
	assert app != unsafe { nil }
	defer { assert C.vtk_app_free(app) }
	assert C.vtk_app_init(app, true)
	window := C.vtk_app_window(app, c'CFabric', 40, 12)
	assert window != unsafe { nil }
	assert C.vtk_label(window, c'Hello from native V') != unsafe { nil }
	assert C.vtk_app_step(app, 0)
	assert C.vtk_app_copy_snapshot(app, unsafe { nil }, 0) > 0
	println('VTK rendered a frame through its C API')
}
