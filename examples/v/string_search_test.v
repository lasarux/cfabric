fn split_at_first(text string, sep string) (string, string, bool) {
	if i := text.index(sep) {
		return text[..i], text[i + sep.len..], true
	}
	return text, '', false
}

fn test_string_search() {
	text := 'α::β::γ'
	assert (text.index('::') or { -1 }) == 2
	assert (text.last_index('::') or { -1 }) == 6
	assert (text.index('') or { -1 }) == 0
	assert (text.last_index('') or { -1 }) == text.len
	assert ('aaaa'.last_index('aa') or { -1 }) == 2
	assert (text.index('z') or { -1 }) == -1
	assert (text.last_index('z') or { -1 }) == -1
	assert ('a'.last_index('aa') or { -1 }) == -1
	assert (''.index('') or { -1 }) == 0
	assert (''.last_index('') or { -1 }) == 0

	assert text.contains('β::') && text.contains('') && !text.contains('z')
	assert text.starts_with('α::') && text.ends_with('::γ')
	assert !text.starts_with('β') && !text.ends_with('β')
	assert 'a'.starts_with('') && 'a'.ends_with('')
	assert !'a'.starts_with('aa') && !'a'.ends_with('aa')
}

fn test_string_slices() {
	text := 'α::β::γ'
	assert text[..2] == 'α' && text[4..6] == 'β' && text[8..] == 'γ'
	assert text[..] == text && text[2..2] == '' && text[text.len..] == ''
	assert text[4..text.len] == 'β::γ'
	before, after, found := split_at_first(text, '::')
	assert found && before == 'α' && after == 'β::γ'
	original, rest, missing := split_at_first(text, 'z')
	assert !missing && original == text && rest == ''
}
