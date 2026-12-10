struct Separator {
	integer string = ' '
	decimal string = '.'
}

@[markused]
type SeparatorOptions = string | Separator

enum SeparatorPreset {
	compact
	readable
}

type SeparatorModel = SeparatorPreset | Separator

const compact_model = SeparatorModel(SeparatorPreset.compact)
const custom_model = SeparatorModel(Separator{integer: '_'})

struct Formatting {
	separator SeparatorOptions
}

fn normalize(options SeparatorOptions) Separator {
	return match options {
		string { Separator{ integer: options } }
		Separator { options }
	}
}

fn choose(custom bool) SeparatorOptions {
	if custom {
		return Separator{ integer: '.', decimal: ',' }
	}
	return ','
}

fn test_sum_type_variants() {
	assert normalize(',').integer == ','
	assert normalize(choose(true)).decimal == ','

	mut value := choose(false)
	before := value
	value = Separator{ integer: '_' }
	assert normalize(before).integer == ','
	assert normalize(value).integer == '_'

	box := Formatting{ separator: SeparatorOptions('-') }
	assert normalize(box.separator).integer == '-'
	assert normalize(Formatting{}.separator).integer == ''
}

fn describe_model(model SeparatorModel) string {
	return match model {
		SeparatorPreset {
			if model == .compact { 'compact' } else { 'readable' }
		}
		Separator { model.integer + model.decimal }
	}
}

fn test_sum_type_constants() {
	assert describe_model(compact_model) == 'compact'
	assert describe_model(custom_model) == '_.'
}
