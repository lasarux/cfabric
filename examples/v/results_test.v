struct Metadata {
	version string
}

fn metadata(available bool) !Metadata {
	if !available {
		return error('metadata unavailable')
	}
	return Metadata{ version: '1.2.3' }
}

const bundled = metadata(true) or { Metadata{ version: 'unknown' } }
const signed_magnitude = u64(1) << 63

fn test_result_values() ! {
	assert bundled.version == metadata(true)!.version
	fallback := metadata(false) or { Metadata{ version: err.msg() } }
	assert fallback.version == 'metadata unavailable'
	assert signed_magnitude > u64(9_223_372_036_854_775_807)
}
