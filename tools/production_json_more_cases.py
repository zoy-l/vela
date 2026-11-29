"""Typed payload scale, Unicode/escape content, schema width/depth and parser boundaries."""

import json


def json_more_cases():
    records = []
    def add(name, kind, value, target, body, expected=42, argument=0, declarations='', text='Vela', source=None, error=None):
        source = source if source is not None else json.dumps(value, ensure_ascii=False, separators=(',', ':'))
        specification = dict(input=source, code='', path='', expected='', actual='', offset=-1, expected_text=text)
        if error:
            specification.update(error)
        records.append(dict(name='json/' + name, kind=kind, family='Json', size=len(value) if isinstance(value, list) else 1,
            expected=expected, argument=argument, setup='jsonSource = ' + json.dumps(source, ensure_ascii=False) + ';',
            declarations=declarations, body=f'const result = JSON.safeParse<{target}>(jsonSource); ' + body, json=specification))
    for count in (1, 64, 4096):
        body = f'if (!result.success || result.value.length != {count}) {{ return 0; }} let total = 0; let rank = 0; '
        body += "for (const item in result.value) { if (item.text != 'Vela') { return 0; } rank++; total += rank * (item.value + item.text.length); } return total;"
        add(f'scale/{count}', 'JsonArray', [dict(value=42, text='Vela') for _ in range(count)], 'JsonItem[]', body, expected=46 * count * (count + 1) // 2)
    for length in (64, 1024):
        text = '播放器🎮\\\"\n\t' * length
        count = 32
        body = f'if (!result.success || result.value.length != {count}) {{ return 0; }} let total = 0; let rank = 0; '
        body += f'for (const item in result.value) {{ if (item.text != {json.dumps(text, ensure_ascii=False)}) {{ return 0; }} rank++; total += rank * (item.value + item.text.length); }} return total;'
        add(f'escaped_text/{length}', 'JsonArray', [dict(value=42, text=text) for _ in range(count)], 'JsonItem[]', body,
            expected=(42 + len(text)) * count * (count + 1) // 2, text=text)
    for depth in (8, 32):
        value = [dict(value=42, text='Vela') for _ in range(64)]
        target = 'JsonItem[]'
        projection = 'result.value'
        for _ in range(depth):
            value = dict(value=value)
            target = 'JsonBox<' + target + '>'
            projection += '.value'
        body = f'if (!result.success) {{ return 0; }} const items = {projection}; if (items.length != 64) {{ return 0; }} '
        body += "let total = 0; let rank = 0; for (const item in items) { if (item.text != 'Vela') { return 0; } rank++; total += rank * (item.value + item.text.length); } return total;"
        add(f'depth/{depth}', 'JsonNested', value, target, body, expected=46 * 64 * 65 // 2, argument=depth)
    for width in (8, 32):
        count = 64
        declaration = f'class Wide{width} {{ ' + ' '.join(f'f{field}: int;' for field in range(width)) + ' text: string; }'
        value = [{**{f'f{field}': 42 + index + field for field in range(width)}, 'text': 'Vela'} for index in range(count)]
        consume = ' + '.join(f'item.f{field}' for field in range(width))
        body = f'if (!result.success || result.value.length != {count}) {{ return 0; }} let total = 0; let rank = 0; '
        body += f"for (const item in result.value) {{ if (item.text != 'Vela') {{ return 0; }} rank++; total += rank * ({consume} + item.text.length); }} return total;"
        expected = sum((index + 1) * (width * (42 + index) + width * (width - 1) // 2 + 4) for index in range(count))
        add(f'fields/{width}', 'JsonWide', value, f'Wide{width}[]', body, expected, width, declaration)
    for name, source, kind, code in [('syntax', '?', 'JsonSyntax', 'syntax_error'),
        ('integer_overflow', '9223372036854775808', 'JsonNumberError', 'number_out_of_range'),
        ('integer_underflow', '-9223372036854775809', 'JsonNumberError', 'number_out_of_range'),
        ('double_overflow', '1e999', 'JsonNumberError', 'number_out_of_range')]:
        body = f"if (result.success) {{ return 0; }} const error = result.error; return error.code == '{code}' && error.path == '$' && error.offset == 0 && error.expected == null && error.actual == null ? 42 : 0;"
        add('boundary/' + name, kind, None, 'int', body, source=source,
            error=dict(code=code, path='$', offset=0))
    for name, value in [('minimum', -(2**63)), ('maximum', 2**63 - 1)]:
        add('boundary/int64_' + name, 'JsonIntBoundary', value, 'int',
            f'return result.success && result.value == {value} ? 42 : 0;', argument=value)
    return records
