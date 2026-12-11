struct Pair[A, B] {
	first  A
	second B
}

fn score(label string, points int) Pair[string, int] {
	return Pair[string, int]{ first: label, second: points }
}

fn identity[T](value T) T {
	return value
}

fn (entry &Pair[A, B]) second_value() B {
	return entry.second
}

fn (entry Pair[A, B]) replace[C](value C) Pair[A, C] {
	return Pair[A, C]{ first: entry.first, second: identity[C](value) }
}

fn (entry Pair[A, B]) update[C](mut target C, replacement C) {
	target = replacement
}

struct Counter {
	value int
}

fn (counter Counter) count() int {
	return counter.value
}

fn test_inferred_generic_calls() {
	entry := score('inferred', 42)
	counter := Counter{value: 42}
	assert identity(entry.first) == 'inferred'
	assert identity(42) == 42
	assert identity(counter.count()) == 42
	assert identity(i64(42)) == i64(42)
	assert identity(score('call', 42)).first == 'call'
	assert entry.replace(entry.second).second_value() == 42
	mut target := score('before', 0)
	entry.update(mut target, score('after', 43))
	assert target.first == 'after' && target.second == 43
}

fn read_reference[T](value &T) T {
	return unsafe { *value }
}

fn test_inferred_generic_reference() {
	value := 42
	assert unsafe { read_reference(&value) } == 42
}

fn replace_value[T](mut value T, next T) {
	value = next
}

fn replace_through_pointer[T](value &T, next T) {
	unsafe { replace_value(mut *value, next) }
}

fn test_mutable_generic_scalar() {
	mut value := 'first'
	replace_value(mut value, 'second')
	assert value == 'second'
	replace_through_pointer(&value, 'third')
	assert value == 'third'
	mut number := 5
	replace_value(mut number, 42)
	assert number == 42
}

fn read_reflected_reference[T](mut value T) int {
	$for item in T.fields {
		$if item.typ is int {
			return read_reference(&value.$(item.name))
		}
	}
	return 0
}

fn retained_field(value int) &int {
	counter := Counter{value: value}
	return &counter.value
}

fn test_record_field_references() {
	mut value := Counter{value: 42}
	assert read_reflected_reference(mut value) == 42
	first := retained_field(7)
	second := retained_field(9)
	assert unsafe { *first } == 7
	assert unsafe { *second } == 9
}

fn test_generic_struct_instances() {
	entry := score('round one', 42)
	assert entry.first == 'round one'
	assert entry.second == 42

	flags := Pair[bool, i64]{true, i64(9_000_000_000)}
	assert flags.first
	assert flags.second == i64(9_000_000_000)
}

fn test_generic_calls_and_methods() {
	entry := score(identity[string]('round two'), identity[int](45))
	assert entry.second_value() == 45

	updated := entry.replace[i64](i64(12_000_000_000))
	assert updated.first == 'round two'
	assert updated.second_value() == i64(12_000_000_000)
}

type Whole = int | i64
type Number = Whole | f64

struct Measurement[T Number] {
	value T
}

fn double[T Number](value T) T {
	return value + value
}

fn (entry Pair[A, B]) replace_number[C Number](value C) Pair[A, C] {
	return entry.replace[C](value)
}

fn test_generic_sum_constraints() {
	assert double[int](3) == 6
	assert double[f64](1.25) == 2.5
	measurement := Measurement[i64]{value: i64(9_000_000_000)}
	assert double[i64](measurement.value) == i64(18_000_000_000)
	entry := score('round three', 7).replace_number[f64](2.5)
	assert entry.first == 'round three' && entry.second == 2.5
}

type Count = int

enum Mode {
	idle
}

interface Counted {
	count() int
}

struct OptionalCount {
	value ?int
}

fn classify[T](value T) string {
	$if T is $alias && T.unaliased_typ is int {
		return 'integer alias'
	} $else $if T.unaliased_typ is $enum && T !is int {
		return 'enum'
	} $else $if value is Counted {
		return 'counted'
	} $else $if T is $array_fixed {
		return 'fixed array'
	} $else $if T is $array_dynamic {
		return 'array'
	} $else $if T is $option {
		return 'option'
	} $else {
		return 'other'
	}
}

fn test_comptime_type_checks() {
	assert classify[Count](Count(1)) == 'integer alias'
	assert classify[Mode](Mode.idle) == 'enum'
	assert classify[Counter](Counter{value: 1}) == 'counted'
	assert classify[[2]int]([1, 2]!) == 'fixed array'
	assert classify[[]int]([1, 2]) == 'array'
	missing := OptionalCount{}
	assert classify(missing.value) == 'option'
	assert classify[int](1) == 'other'
}

fn test_shorthand_enum_membership() {
	mode := Mode.idle
	assert mode in [.idle]
	assert !(mode !in [.idle])
}

struct Row {
	Counter
	header string
	body string
}

fn describe_fields[T](value T) string {
	mut description := ''
	$for item in T.fields {
		$if item.is_embed {
			description += 'embed:' + item.name + ';'
		} $else $if item.typ is string {
			description += item.name + '=' + value.$(item.name) + ';'
		}
	}
	return description
}

fn test_comptime_field_loop() {
	assert describe_fields[Row](Row{header: 'A', body: 'B'}) == 'embed:Counter;header=A;body=B;'
	assert describe_fields(1) == ''
}

struct Metadata {
	title string @[json: 'display title'; required]
	count int
}

fn describe_attributes[T]() string {
	mut description := ''
	$for item in T.fields {
		$if item.is_shared || item.typ is $shared {
			panic('unexpected shared field')
		}
		for attr in item.attrs {
			description += item.name + '=' + attr + ';'
		}
	}
	return description
}

fn test_comptime_field_attributes() {
	assert describe_attributes[Metadata]() == "title=json: 'display title';title=required;"
}

struct Defaults {
	value int = 5
}

struct RequiredValue {
	name string @[required]
}

fn default_literal[T]() T {
	return T{}
}

fn zero_value[T]() T {
	return $zero(T)
}

fn cast_value[T](value T) T {
	return T(value)
}

fn indirections[T]() int {
	$if T.indirections == 0 {
		return 0
	} $else $if T.indirections > 1 {
		return 2
	} $else {
		return 1
	}
}

fn test_generic_default_values() {
	assert default_literal[Defaults]().value == 5
	assert default_literal[int]() == 0
	assert default_literal[[]int]().len == 0
	assert default_literal[RequiredValue]().name == ''
	assert zero_value[Defaults]().value == 5
	assert zero_value[string]() == ''
	assert cast_value[string]('text') == 'text'
	assert cast_value[bool](true)
	assert indirections[int]() == 0
	assert indirections[&int]() == 1
	assert indirections[&&int]() == 2
}

const top_level_function_name = @FN

fn generic_function_name[T]() string {
	return @FN
}

fn test_function_name_literal() {
	assert top_level_function_name == ''
	assert @FN == 'test_function_name_literal'
	assert generic_function_name[int]() == 'generic_function_name'
}

struct Dimensions {
mut:
	width int
	height int
	label string
}

fn set_dimension(mut dimensions Dimensions, name string, value int) {
	$for field in Dimensions.fields {
		$if field.typ is int {
			if name == field.name {
				dimensions.$(field.name) = value
			}
		}
	}
}

fn test_assign_reflected_field() {
	mut dimensions := Dimensions{width: 4, height: 2, label: 'frame'}
	set_dimension(mut dimensions, 'height', 42)
	set_dimension(mut dimensions, 'label', 0)
	assert dimensions.width == 4 && dimensions.height == 42 && dimensions.label == 'frame'
}

const window_border = 2
const window_label = 'dimensions'

fn lower_value[T](first T, second T) T {
	return if first < second { first } else { second }
}

fn test_infer_generic_expression_type() {
	dimensions := Dimensions{width: 7, height: 4, label: 'frame'}
	assert identity(dimensions.width - 1 + window_border) == 8
	assert identity((dimensions.width - window_border) * dimensions.height) == 20
	assert identity(10 + 0.5) == 10.5
	assert identity(u8(6) * 2) == u8(12)
	assert identity('V' + '!') == 'V!'
	assert lower_value(lower_value(dimensions.width - 1, dimensions.height),
		dimensions.width - window_border) == 4
	assert identity(identity(7)) == 7
	assert lower_value(identity(dimensions.width), identity(dimensions.height + 1)) == 5
	assert lower_value(dimensions.width / (19 / window_label.len), window_label.len - 1) == 7
	assert identity(dimensions.label.len) == 5
	assert identity('abc'.len) == 3
}

fn test_infer_generic_from_typed_argument_after_literal() {
	fraction := f64(2.5)
	assert lower_value(0, fraction) == 0.0
	assert lower_value(2, 1.5) == 1.5
	tiny := u8(8)
	assert lower_value(6, tiny) == u8(6)
	short_fraction := f32(1.5)
	assert lower_value(1.25, short_fraction) == f32(1.25)
}

fn test_infer_generic_from_map_subscript() {
	paths := {'files': ['notes.txt']}
	name := 'files'
	assert identity(paths[name]) == ['notes.txt']
}

fn first_item[T](values []T) T {
	return values[0]
}

fn pick_item[K, V](values map[K]V, key K) V {
	return values[key]
}

fn test_infer_generic_collection_parameter() {
	paths := {'files': ['notes.txt']}
	assert first_item(pick_item(paths, 'files')) == 'notes.txt'
	words := ['report.txt']
	assert first_item(words) == 'report.txt'
}

fn optional_payload[T](value ?T) T {
	return value or { T{} }
}

fn absent_payload[F](value F) int {
	return optional_payload(F(none))
}

fn test_infer_generic_option_payload() {
	value := ?int(7)
	assert optional_payload(value) == 7
	assert absent_payload(value) == 0
}

fn type_only() Dimensions {
	panic('typeof evaluated its operand')
	return Dimensions{}
}

fn type_description[T](value T) string {
	return '${T.name}'
}

fn test_typeof_name() {
	assert typeof(type_only()).name == 'Dimensions'
	assert typeof(2 + 5).name == 'int'
	assert typeof(Count(7)).name == 'Count'
	assert type_description(Count(7)) == 'Count'
	mut types := []string{}
	$for field in Dimensions.fields {
		types << typeof(field.typ).name
	}
	assert types == ['int', 'int', 'string']
}

fn match_type[T](value T) string {
	$match T.typ {
		int { return 'integer' }
		Count { return 'alias' }
		$else {}
	}
	return $match T.unaliased_typ {
		int, i64 { 'integer' }
		$float { 'float' }
		string { value }
		$else { 'other' }
	}
}

fn test_comptime_type_match() {
	assert match_type(Count(7)) == 'alias'
	assert match_type(7) == 'integer'
	assert match_type(i64(7)) == 'integer'
	assert match_type(1.5) == 'float'
	assert match_type('text') == 'text'
	assert match_type(true) == 'other'
	mut count := 0
	$for field in Dimensions.fields {
		$match field.typ {
			int { count += 1 }
			$else {}
		}
	}
	assert count == 2
}

fn classify_pointee[T]() string {
	$if T.pointee_type is $interface {
		return 'interface'
	} $else $if T.pointee_type.pointee_type is int {
		return 'pointer to int'
	}
	return $match T.pointee_type {
		int { 'int' }
		$else { 'other' }
	}
}

fn test_comptime_pointee_type() {
	assert classify_pointee[int]() == 'other'
	assert classify_pointee[&int]() == 'int'
	assert classify_pointee[&&int]() == 'pointer to int'
	assert classify_pointee[&Counted]() == 'interface'
}
