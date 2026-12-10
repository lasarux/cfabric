#!/usr/bin/env python3
"""Exercise Typed Forth diagnostics, checked slices, and the native C ABI."""

import ctypes
import os
import platform
import resource
import shutil
import signal
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
COMPILER = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else ROOT / "cfabric"
LIBRARY = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else ROOT / (
    "libcfabric.dylib" if sys.platform == "darwin" else "libcfabric.so"
)
EXAMPLES = ROOT / "examples" / "tforth"
SUM_EXAMPLE = EXAMPLES / "sum.tforth"
STDLIB = EXAMPLES / "stdlib"
STDLIB_INPUTS = tuple(STDLIB / name for name in ("demo.tforth", "math.tforth", "text.tforth"))
STDLIB_OUTPUT = "Hello from the TForth library!\n198\n42\n"
JSON = STDLIB / "json.tforth"
JSON_DEMO = EXAMPLES / "json_demo.tforth"
REPL = EXAMPLES / "repl.tforth"
REPL_BANNER = 'TForth REPL (+ - * . DUP DROP ." S" TYPE CR SPACE SPACES EMIT BYE)\n'
REPL_INPUT = (
    '21\n." Hello World" CR\nDUP + .\n6 7 *\n4 - .\n99 DROP\n'
    'S" Hello WOrld" CR\nTYPE CR\nS" Hello WOrld" TYPE CR\n'
    'S" First" s" Second"tYpE SPACE TYPE CR\n." Hello World"\nBYE\n0 .\n'
)
REPL_OUTPUT = REPL_BANNER + "Hello World\n42\n38\n\nHello WOrld\nHello WOrld\nSecond First\nHello World"
EXAMPLE_OUTPUTS = {
    "c_interop.tforth": "Calling C functions\nabs(-42) = 42\n",
    "factorial.tforth": "5! = 120\n",
    "fibonacci.tforth": "fib(10) = 55\n",
    "first_negative.tforth": "First negative index = 2\n",
    "gcd.tforth": "gcd(1071, 462) = 21\n",
    "ownership.tforth": "Updated slice value = 42\n",
    "string_compare.tforth": "compare(alpha, beta) = -1\n",
    "strings.tforth": "Hello from memory!\n",
    "sum.tforth": "sum([10, 12, 20]) = 42\n",
    "wrapping_counter.tforth": "Counter after INT64_MAX = -9223372036854775808\n",
}
I64 = ctypes.c_longlong
UNSAFE = "--tforth-unsafe"
UNSAFE_EXAMPLES = {"c_interop.tforth", "string_compare.tforth"}


def run(*args, expected=0, error="", stdout=None, no_opt=False, program=COMPILER, input_text=None):
    env = os.environ.copy()
    if no_opt:
        env["CF_NO_OPT"] = "1"
    else:
        env.pop("CF_NO_OPT", None)
    result = subprocess.run(
        [program, *args], env=env, input=input_text, capture_output=True, text=True, timeout=10
    )
    assert result.returncode == expected and error in result.stderr, result
    if stdout is not None:
        assert result.stdout == stdout, result
    return result


def test_cli():
    cases = (
        (": main( -- i64 ) 4 SQUARE 26 + ; : square ( i64 -- i64 ) dup * ;", 42),
        (": main ( -- i64 ) 5 factorial ; "
         ": factorial ( i64 -- i64 ) dup 1 > if dup 1 - factorial * else drop 1 then ;", 120),
        (": main ( -- i64 ) 42 true if 1 1 - + then ;", 42),
        (": main ( -- i64 ) false if 1 0 / else 42 then ;", 42),
        (": main ( -- i64 ) 4 2 adjust ; "
         ": adjust ( i64 i64 -- i64 ) locals| step total | total 40 to total total + step - ;", 42),
        (": main ( -- i64 ) 5 product ; : product ( i64 -- i64 ) "
         "dup 1 = if exit then dup 1 - recurse * ;", 120),
        (": main ( -- i64 ) 42 begin dup 0 > while exit repeat 0 + ;", 42),
        (": main ( -- i64 ) false if 1 exit else 42 exit then ;", 42),
        (': main ( -- i64 ) S" x*" drop 1 chars + c@ ;', 42),
        (': main ( -- i64 ) 1 S" x*" drop + c@ ;', 42),
        (": main ( -- i64 ) 0 42 1 begin dup 0 > while 1 - -rot swap rot repeat "
         "drop drop ;", 42),
        (": main ( -- i64 ) 9223372036854775807 1 wrap+ -9223372036854775808 = "
         "-9223372036854775808 1 wrap- 9223372036854775807 = and "
         "-9223372036854775808 -1 wrap* -9223372036854775808 = and if 42 else 1 then ;", 42),
        (": main ( -- i64 ) 9223372036854775806 1 + 9223372036854775807 = "
         "-9223372036854775807 1 - -9223372036854775808 = and "
         "3037000499 3037000499 * 9223372030926249001 = and if 42 else 1 then ;", 42),
        (": main ( -- i64 ) 1 slice-new true if 0 42 slice! then 0 slice@ swap drop ;", 42),
        (": main ( -- i64 ) 1 slice-new 0 42 slice! take_first ; "
         ": take_first ( owned-slice -- i64 ) 0 slice@ swap drop ;", 42),
        (": main ( -- i64 ) 1 slice-new borrow false if dup drop then "
         "head swap drop ; : head ( slice -- i64 ) 0 slice@ swap drop ;", 0),
    )
    output_cases = (
        ("255 . hex ff . base @ decimal . 255 . 2 base ! 5 . #10 base !", "255\nFF\n16\n255\n101\n"),
        ("hex : sixteen ( -- i64 ) 10 ; decimal sixteen . "
         ": use_hex ( -- ) hex 255 . decimal ; use_hex 255 . 36 base ! 35 .", "16\nFF\n255\nZ\n"),
        ("123 <# #s #> type drop cr "
         "12 <# # 58 hold #s -1 sign #> "
         "45 <# #s #> type drop space type drop cr "
         "hex -1 <# #s #> type drop cr", "123\n45 -1:2\nFFFFFFFFFFFFFFFF\n"),
        ("40 >r 2 r@ + . r> . 1 2 2>r 2r@ . . 2r> . .", "42\n40\n2\n1\n2\n1\n"),
        ("true if 40 >r else 7 >r then 2 r> + . "
         "10 >r 3 0 do r> i + >r loop r> .", "42\n13\n"),
        ("40 >r 2 begin r> 1+ >r 1- dup 0= until drop r> .", "42\n"),
        (": add_on_return ( i64 -- i64 ) >r 2 r> + ; 40 add_on_return . "
         "1 slice-new borrow >r r@ drop r> drop drop", "42\n"),
        ("0 10 0 do i + 3 +loop . 0 0 10 do i + -3 +loop . "
         "3 0 do 1 0 do j . loop loop", "18\n22\n0\n1\n2\n"),
        ("-9223372036854775807 9223372036854775807 do i . 2 +loop "
         ": break_two ( -- i64 ) 4 0 do 4 0 do i j + unloop unloop exit loop loop 42 ; "
         "break_two .", "9223372036854775807\n0\n"),
        ("2 0 do 5 0 do unloop i . leave loop loop", "0\n"),
        ("5 negate . -7 abs . 3 8 min . 3 8 max . -17 5 /mod . . "
         "1 63 lshift . -1 63 rshift . 0 -1 u< if 42 . then -1 u.",
         "-5\n7\n3\n8\n-3\n-2\n-9223372036854775808\n1\n42\n18446744073709551615\n"),
        (": shift ( i64 i64 -- i64 ) lshift ; 21 1 shift .", "42\n"),
        ("1 2 nip . 7 9 tuck . . . depth . 42 ?dup + . 0 ?dup .",
         "2\n9\n7\n9\n0\n84\n0\n"),
        ("1 2 3 1 pick . 1 roll . . . 1 slice-new 7 1 roll drop . 1 slice-new 7 nip .",
         "2\n2\n3\n1\n7\n7\n"),
        (": shuffle ( i64 -- ) locals| n | 4 5 6 n pick . n roll . . . ; "
         "0 shuffle 1 shuffle 2 shuffle", "6\n6\n5\n4\n5\n5\n6\n4\n4\n4\n6\n5\n"),
        ("$2a %101010 + #-42 + . $-8000000000000000 . #+7 .",
         "42\n-9223372036854775808\n7\n"),
        ("'A' emit '(' emit '\"' emit ';' emit ' ' emit ''' emit cr", "A(\"; '\n"),
        ("$f0 $aa and . $f0 $aa or . $f0 $aa xor . 0 invert . "
         "true false xor true true xor not and if 42 . then", "160\n250\n90\n-1\n42\n"),
        ("true bool>flag . false bool>flag . 42 flag>bool -1 flag>bool and "
         "0 flag>bool not and if 42 . then", "-1\n0\n42\n"),
        ("42 constant answer variable n variable small i32 variable ready bool "
         "n @ . answer n ! n @ . answer i64>i32 small ! small @ i32>i64 . "
         "true ready ! ready @ if 1 . then", "0\n42\n42\n1\n"),
        (": bump ( -- i64 ) counter dup @ 1+ swap ! counter @ ; "
         "variable counter bump . bump .", "1\n2\n"),
        ("variable a variable b 42 true if a else b then ! a @ . b @ .", "42\n0\n"),
        ("42 : helper ( -- ) ; 7 constant n n + . true constant enabled "
         "enabled if 'Y' emit then", "49\nY"),
        ("2variable pair 10 42 pair 2! pair 2@ . . pair @ . "
         "2variable flags bool true false flags 2! flags 2@ not and if 7 . then",
         "42\n10\n42\n7\n"),
        ("3 bytes-new borrow-mut 'A' swap C! borrow-mut char+ 'B' swap C! "
         "borrow-mut 2 + 'C' swap C! borrow bytes-len type cr drop", "ABC\n"),
        ("1 slice-new borrow-mut 0 42 slice! drop 0 slice@ . drop", "42\n"),
        (": consume_bytes ( owned-bytes -- i64 ) bytes-len swap drop ; "
         "3 bytes-new consume_bytes .", "3\n"),
        ("S\" hello\" 2 /string type cr S\" ab\" S\" abc\" compare . "
         "S\" abc\" S\" ab\" compare . S\" \" S\" \" compare .", "llo\n-1\n1\n0\n"),
        ("S\" hello world world\" S\" world\" search if type else 2drop then cr "
         "S\" hello\" S\" missing\" search not if type else 2drop then cr "
         "S\" hi\" S\" \" search if type else 2drop then cr", "world world\nhello\nhi\n"),
        ('C" hello" count type cr C" " count swap drop . '
         r'S\" A\zB\x21\q" type cr', 'hello\n0\nA\0B!"\n'),
        (r'S\" \xc0\x80" utf8? not S\" \xed\xa0\x80" utf8? not and '
         r'S\" \xf4\x90\x80\x80" utf8? not and S\" \xc2" utf8? not and '
         r'S\" \xe1\xff\x80" utf8? not and if 42 . then', "42\n"),
        ('S" a😀é" utf8 1 4 str-slice type cr S" café" utf8 str>bytes type cr '
         r'S\" \z" utf8 type', "😀\ncafé\n\0"),
        ('S" é" string-new S" 😀" string-append str-len . borrow type cr drop '
         'S" " string-new S" " string-append borrow type drop', "6\né😀\n"),
        (': display ( str -- ) type ; S" café" string-new borrow display drop', "café"),
        ("41 1+ . -1 1- . 0 0= -1 0< and 1 0< not and 1 0= not and if 42 . then",
         "42\n-2\n42\n"),
        ("65 emit space 195 emit 169 emit 0 emit cr", "A é\0\n"),
        ("1 2 3 4 2over . . . . . .", "2\n1\n4\n3\n2\n1\n"),
        ("3 4 1 slice-new true 2over . . 2drop 2drop", "4\n3\n"),
        (": countdown ( i64 -- i64 ) begin 1- dup 0= if exit then again ; 3 countdown . "
         "3 begin dup . 1- dup 0= until drop", "0\n3\n2\n1\n"),
        ("0 5 1 do i + loop . 42 3 3 ?do 1- loop . 0 3 0 ?do i + loop .", "10\n42\n3\n"),
        ("2 0 do i . 3 0 do i . i 1 = if leave then loop i . loop", "0\n0\n1\n0\n1\n0\n1\n1\n"),
        ("-9223372036854775807 9223372036854775807 do i . loop",
         "9223372036854775807\n-9223372036854775808\n"),
        (": select_exit ( bool -- i64 ) 4 0 do if 42 leave else 37 leave then loop ; "
         "true select_exit . false select_exit . 7 7 do i . leave loop", "42\n37\n7\n"),
        (": choose ( i64 -- i64 ) case 1 of 10 endof 2 of 20 endof 30 swap endcase ; "
         "1 choose . 2 choose . 3 choose . true case true of 42 . endof endcase", "10\n20\n30\n42\n"),
        (": increase ( i64 -- i64 ) locals| i | i 1+ ; 41 increase .", "42\n"),
        ("1 slice-new 0 42 slice! borrow 2 0 do i 0= if leave then loop "
         "0 slice@ . 2drop", "42\n"),
    )
    for no_opt in (False, True):
        for source, status in cases:
            run("--lang=tforth", "-e", source, expected=status, no_opt=no_opt)
        for source, stdout in output_cases:
            run("--lang=tforth", "-e", source, stdout=stdout, no_opt=no_opt)
        run("--lang=tforth", "-e", '." Hello, Forth!" cr',
            stdout="Hello, Forth!\n", no_opt=no_opt)
        run("--lang=tforth", "-e", "21 twice\n: twice ( i64 -- i64 ) 2 * ;\n.",
            stdout="42\n", no_opt=no_opt)
        run(UNSAFE, "--lang=tforth", "-e", "unsafe : main ( -- i64 ) -42 i64>i32 abs i32>i64 . 0 ;\n"
            "extern abs ( i32 -- i32 ) ;", stdout="42\n", no_opt=no_opt)
        run("--lang=tforth", "-e", "1 slice-new 0 42 slice! borrow\n"
            ": show_first ( slice -- ) 0 slice@ . drop ;\nshow_first drop",
            stdout="42\n", no_opt=no_opt)
        run("--lang=tforth", "-e", '3 begin dup 0 > while dup . 1 - repeat drop '
            'true if exit then ." continued"',
            stdout="3\n2\n1\n", no_opt=no_opt)
        for name, stdout in EXAMPLE_OUTPUTS.items():
            flags = (UNSAFE,) if name in UNSAFE_EXAMPLES else ()
            run(*flags, EXAMPLES / name, stdout=stdout, no_opt=no_opt)
        run(UNSAFE, "--link", *STDLIB_INPUTS, stdout=STDLIB_OUTPUT, no_opt=no_opt)
        run(UNSAFE, "--link", JSON_DEMO, JSON, stdout="-12.5e+4\n", no_opt=no_opt)
        run("-Dmain=renamed", "-Dabort=exit", SUM_EXAMPLE, no_opt=no_opt)
        run("--lang=tforth", "-e", r': main ( -- i64 ) "(100%); \"quote\" \\ slash\t" type '
            '-2147483648 i64>i32 i32>i64 . 0 ;',
            stdout='(100%); "quote" \\ slash\t-2147483648\n', no_opt=no_opt)
        run("--lang=tforth", "-e", r': main ( -- i64 ) true if S"  café;\n)" else s" no" then '
            'type s" "type s" prefix" drop 3 type ."  done" cr 0 ;',
            stdout=" café;\\n)pre done\n", no_opt=no_opt)
        run("--lang=tforth", "-e", ': main ( -- i64 ) s" end of line\n type 0 ;',
            stdout="end of line", no_opt=no_opt)
        for count in ("-1", "4"):
            run("--lang=tforth", "-e", f': main ( -- i64 ) s" abc" drop {count} type 0 ;',
                expected=-signal.SIGABRT, no_opt=no_opt)
        for byte in ("-1", "256"):
            run("--lang=tforth", "-e", f"{byte} emit", expected=-signal.SIGABRT, no_opt=no_opt)
        for source in ("-1 bytes-new drop", "0 bytes-new borrow-mut 65 swap c! drop",
                       "1 bytes-new borrow-mut 1 + 65 swap c! drop",
                       "1 bytes-new borrow-mut 256 swap c! drop"):
            run("--lang=tforth", "-e", source, expected=-signal.SIGABRT, no_opt=no_opt)
        run("--lang=tforth", "-e", "1 base !", expected=-signal.SIGABRT, no_opt=no_opt)
        for source in ('S" x" -1 /string 2drop', 'S" x" 2 /string 2drop',
                       'S" abc" drop 4 S" a" search drop 2drop',
                       'S" a" drop -1 S" b" compare drop',
                       'S" abc" drop count 2drop',
                       r'S\" \xc0\x80" utf8 drop',
                       r'S\" \xed\xa0\x80" string-new drop',
                       'S" é" utf8 1 1 str-slice drop', 'S" é" utf8 0 1 str-slice drop',
                       'S" x" utf8 1 1 str-slice drop'):
            run("--lang=tforth", "-e", source, expected=-signal.SIGABRT, no_opt=no_opt)
        run("--lang=tforth", "-e", ': main ( -- i64 ) S" xé" drop CHAR+ C@ 1 CHARS - ;',
            expected=194, no_opt=no_opt)
        for body in ('S" " drop C@', 'S" x" drop CHAR+ C@', 'S" " drop CHAR+ drop 0'):
            run("--lang=tforth", "-e", f": main ( -- i64 ) {body} ;",
                expected=-signal.SIGABRT, no_opt=no_opt)
        for offset in (-1, 2):
            run("--lang=tforth", "-e", f': main ( -- i64 ) S" x" drop {offset} + drop 0 ;',
                expected=-signal.SIGABRT, no_opt=no_opt)
        for body in ("0 slice-new 0 slice@ swap drop", "1 slice-new -1 slice@ swap drop",
                     "1 slice-new 1 42 slice! drop 0", "-1 slice-new drop 0",
                     "1152921504606846976 slice-new drop 0"):
            run("--lang=tforth", "-e", f": main ( -- i64 ) {body} ;",
                expected=-signal.SIGABRT, no_opt=no_opt)
        for body, error in (
            ("-9223372036854775808 negate", "signed integer overflow"),
            ("-9223372036854775808 abs", "signed integer overflow"),
            ("1 0 /mod drop", "division by zero"),
            ("-9223372036854775808 -1 /mod drop", "signed integer overflow"),
            ("9223372036854775807 1 + drop 0", "signed integer overflow"),
            ("-9223372036854775808 1 - drop 0", "signed integer overflow"),
            ("9223372036854775807 1+ drop 0", "signed integer overflow"),
            ("-9223372036854775808 1- drop 0", "signed integer overflow"),
            ("3037000500 3037000500 * drop 0", "signed integer overflow"),
            ("1 0 /", "division by zero"),
            ("-9223372036854775808 -1 mod", "signed integer overflow"),
            ("2147483648 i64>i32 drop 0", "integer conversion out of range"),
            ("-2147483649 i64>i32 drop 0", "integer conversion out of range"),
            ("2147483648", "integer conversion out of range"),
        ):
            run("--lang=tforth", "-e", f": main ( -- i64 ) {body} ;",
                expected=-signal.SIGTRAP, error=error, no_opt=no_opt)
    run("--lang=typed-forth", "-e", ": main ( -- i64 ) 0 ;")
    run("--overflow-checks", "--lang=tforth", "-e", ": main ( -- i64 ) 1 1 - ;")

    rejected = (
        ("1 <# #s #> 2drop dup", "cannot copy an owned-bytes"),
        ("1 <# #s #> drop swap drop drop", "with a live borrow"),
        ("r>", "stack underflow at 'r>'"),
        ("42 >r", "return stack must be empty"),
        ("1 slice-new >r r@", "cannot copy an owned-slice"),
        ("1 slice-new borrow >r drop", "with a live borrow"),
        ("1 slice-new borrow >r 0 42 slice! r> 0 slice@ drop 2drop", "with a live borrow"),
        ("true if 1 >r then", "return stack depth differs at 'then'"),
        ("1 0 do 1 >r loop", "return stack depth differs at 'loop'"),
        ("1 case 1 of 1 >r endof endcase", "return stack depth differs at 'endcase'"),
        ("unloop", "requires an enclosing DO or ?DO"),
        ("2 0 do j drop loop", "J requires two enclosing counted loops"),
        ("2 0 do unloop loop", "counted loop removed by UNLOOP"),
        ("2 0 do true if unloop then loop", "counted-loop state differs at 'then'"),
        ("2 0 do true +loop", "expects i64, got bool"),
        ("1 64 lshift", "shift count out of range"),
        ("1 -1 rshift", "shift count out of range"),
        ("1 slice-new tuck", "stack underflow"),
        ("0 1 slice-new tuck", "cannot copy an owned-slice"),
        ("1 slice-new 0 pick", "cannot copy an owned-slice"),
        ("1 1 pick", "stack index out of range"),
        ("1 -1 roll", "stack index out of range"),
        (": p ( i64 -- ) locals| n | 1 true n pick ;", "needs a literal index"),
        (": p ( i64 -- ) ?dup ;", "?DUP requires a known integer stack value"),
        ("1 slice-new borrow nip drop", "with a live borrow"),
        ("drop", "stack underflow at 'drop'"),
        ("1 2 3 2over", "stack underflow at '2over'"),
        ("1 slice-new 2 3 4 2over", "cannot copy an owned-slice with '2over'"),
        ("1 1 slice-new 3 4 2over", "cannot copy an owned-slice with '2over'"),
        ("true 1+", "expects i64, got bool"),
        ("true 0=", "expects i64, got bool"),
        ("true 1 and", "'and' expects i64, got bool"),
        ("1 false xor", "'xor' expects bool, got i64"),
        ("1 \"text\" or", "'or' expects bool or i64, got cstr"),
        ("1 bool>flag", "expects bool, got i64"),
        ("true flag>bool", "expects i64, got bool"),
        ("1 not", "'not' expects bool, got i64"),
        ("123 @", "'@' expects a variable cell, got i64"),
        ("1 S\" abc\" drop !", "'!' expects a variable cell, got c-addr"),
        ("variable flag bool 1 flag !", "'!' expects bool, got i64"),
        ("variable x 42 constant x", "duplicate word 'x'"),
        ("42 constant main", "main requires a word definition"),
        ("1 2 + constant total", "CONSTANT requires a preceding scalar literal"),
        ("variable n n 2@ 2drop", "'2@' requires a two-cell variable"),
        ("2variable pair bool true 1 pair 2!", "'2!' expects bool, got i64"),
        ("65 S\" abc\" drop C!", "'C!' expects mut-c-addr, got c-addr"),
        ("1 bytes-new dup", "cannot copy an owned-bytes"),
        ("1 bytes-new borrow-mut dup", "cannot copy a mut-c-addr"),
        ("1 bytes-new borrow swap borrow-mut", "with a live borrow"),
        ("1 bytes-new borrow-mut swap borrow", "with a live borrow"),
        ("2 bytes-new borrow char+ swap drop drop", "with a live borrow"),
        ("2 bytes-new borrow 1 + swap drop drop", "with a live borrow"),
        ("2 bytes-new borrow-mut 1 + swap drop drop", "with a live borrow"),
        ("1 slice-new borrow-mut swap 0 slice@ drop drop drop", "with a live borrow"),
        ("1 bytes-new borrow dispose : dispose ( owned-bytes c-addr -- ) drop drop ;",
         "with a live borrow"),
        (r'S\" \xQ1" 2drop', "expected two hexadecimal digits after"),
        (r'S\" \j" 2drop', "unsupported string escape"),
        (r'S\" missing 2drop', "unterminated escaped string literal"),
        ('C" ' + "a" * 256 + '" drop', "counted string exceeds 255 bytes"),
        ("1 bytes-new borrow bytes-len 1 /string drop swap drop drop", "with a live borrow"),
        ('1 bytes-new borrow bytes-len S" " search 2drop swap drop drop', "with a live borrow"),
        ('S" x" string-new dup', "cannot copy a string"),
        ('S" x" string-new borrow-mut', "borrow-mut requires an owned byte buffer or slice"),
        ('S" x" string-new borrow 0 1 str-slice swap drop drop', "with a live borrow"),
        ('S" x" string-new borrow str>bytes drop swap drop drop', "with a live borrow"),
        ('S" x" string-new borrow swap S" y" string-append drop drop', "with a live borrow"),
        ('S" x" string-new borrow str>bytes string-append drop', "with a live borrow"),
        ('1 bytes-new borrow bytes-len utf8 swap borrow-mut', "with a live borrow"),
        ("true emit", "expects i64, got bool"),
        ("i", "'i' requires an enclosing DO or ?DO"),
        ("leave", "'leave' requires an enclosing DO or ?DO"),
        ("begin 0 until", "'until' expects bool, got i64"),
        ("begin 0 false until drop", "stack depth differs at 'until'"),
        ("begin 0 again", "stack depth differs at 'again'"),
        ("2 true do loop", "'do' expects i64, got bool"),
        ("2 0 do", "expected 'loop'"),
        ("0 0 ?do 42 leave loop drop", "stack depth differs at 'leave'"),
        ("1 slice-new 2 0 do borrow loop 2drop", "stack depth differs at 'loop'"),
        ("1 slice-new borrow 2 0 do i 0= if leave then loop swap drop drop", "live borrow"),
        ("1 slice-new 1 slice-new 2 0 do i 0= if swap leave then loop 2drop",
         "ownership differs at 'loop'"),
        ("1 case true of endof endcase", "'of' expects i64, got bool"),
        ("1 case 1 of endcase", "expected 'endof'"),
        ("1 case 1 of endof", "expected 'endcase'"),
        ("1 case 1 of 42 endof endcase", "stack depth differs at 'endcase'"),
        ("1 slice-new 1 slice-new 1 case 0 of swap endof endcase 2drop",
         "ownership differs at 'endcase'"),
        ("1 slice-new", "'top-level code' leaves 1 stack values, expected 0"),
        ("1 slice-new exit", "'top-level code' leaves 1 stack values, expected 0"),
        ("1 slice-new borrow\n: helper ( -- ) ;\nswap drop drop",
         "line 3: tforth: cannot 'drop' an owned-slice with a live borrow"),
        ('." Hello" : main ( -- i64 ) 0 ;', "top-level code cannot be combined with an explicit main"),
        (": main ( -- i64 ) 0 ;\n42 .", "line 2: tforth: top-level code"),
        ("true if : helper ( -- ) ; then", "expected 'then'"),
        ("recurse", "RECURSE requires a word definition"),
        (": main ( -- i64 )\n dup ;", "line 2: tforth: stack underflow"),
        (": main ( -- i64 ) 1 true + ;", "expects i64, got bool"),
        (": main ( -- i64 ) 1 if 1 else 2 then ;", "expects bool, got i64"),
        (": main ( -- i64 ) true if 1 then ;", "stack depth differs"),
        (": main ( -- i64 ) true if true else 1 then ;", "stack types differ"),
        (": main ( -- i64 ) 1 begin dup 0 > while drop true repeat ;", "stack types differ"),
        (": main ( -- i64 ) 1 slice-new dup drop drop 0 ;", "cannot copy an owned-slice"),
        (": main ( -- i64 ) 1 slice-new 0 over drop drop 0 ;", "cannot copy an owned-slice"),
        (": main ( -- i64 ) 1 slice-new 0 2dup 2drop 2drop 0 ;", "cannot copy an owned-slice"),
        (": main ( -- i64 ) 1 slice-new borrow swap drop drop 0 ;", "live borrow"),
        (": main ( -- i64 ) 1 slice-new borrow >r 0 1 slice! r> 0 slice@ drop 2drop 0 ;", "live borrow"),
        (": main ( -- i64 ) 1 slice-new borrow dup drop swap drop drop 0 ;", "live borrow"),
        (": main ( -- i64 ) 1 slice-new drop drop 0 ;", "stack underflow"),
        (": main ( -- i64 ) 1 slice-new dispose drop 0 ; : dispose ( owned-slice -- ) drop ;",
         "stack underflow"),
        (": main ( -- i64 ) 1 slice-new borrow dispose 0 ; "
         ": dispose ( owned-slice slice -- ) drop drop ;", "live borrow"),
        (": main ( -- i64 ) 1 slice-new 0 ;", "leaves 2 stack values, expected 1"),
        (": main ( -- i64 ) 1 slice-new 0 exit ;", "leaves 2 stack values, expected 1"),
        (": main ( -- i64 ) 1 sample ; : sample ( i64 -- i64 ) locals| value | "
         "true to value value ;", "expects i64, got bool"),
        (": escape ( slice -- slice ) ;", "borrowed slice cannot be returned"),
        (": main ( -- i64 ) 9223372036854775808 ;", "literal out of range"),
        ("$8000000000000000 .", "i64 literal out of range"),
        ("$-8000000000000001 .", "i64 literal out of range"),
        ("%102 .", "unknown word '%102'"),
        ("$G .", "unknown word '$G'"),
        ("# .", "stack underflow at '#'"),
        (": main ( -- i64 ) missing ;", "unknown word"),
        (": main ( -- i64 ) 0 ; : main ( -- i64 ) 0 ;", "duplicate word"),
        (": main ( -- i64 ) 0 ( unclosed", "unterminated comment"),
        (": main ( -- i64 ) true if 0 ;", "expected 'then'"),
        (': main ( -- i64 ) "unclosed', "unterminated string literal"),
        (r': main ( -- i64 ) "NUL\0" type 0 ;', "unsupported string escape"),
        (': main ( -- i64 ) s" abc" drop drop 0 type 0 ;', "stack underflow at 'type'"),
        (': main ( -- i64 ) "abc" 3 type 0 ;', "expects c-addr, got cstr"),
        ("extern abs ( i32 -- i32 ) ;", "raw extern declarations require --tforth-unsafe"),
        ("unsafe : worker ( -- ) ;", "unsafe definitions require --tforth-unsafe"),
        (": fgetc ( -- i64 ) 42 ;", "reserved word name 'fgetc'"),
    )
    for source, error in rejected:
        run("--lang=tforth", "-e", source, expected=1, error=error)
    run("--verilog", "--lang=tforth", "-e", ": main ( -- i64 ) 1 0 / ;",
        expected=1, error="requires a target with integer traps")


def test_unsafe_words():
    cases = (
        ("extern puts ( cstr -- i32 ) ; unsafe : main ( -- i64 ) 1 puts drop 0 ;", "expects cstr, got i64"),
        ("extern consume ( owned-slice -- ) ;", "cannot take slice arguments"),
        ("extern strdup ( cstr -- cstr ) ;", "results must be i32, i64 or bool"),
        ('extern puts ( cstr -- i32 ) ; : safe ( -- ) "hi" puts drop ;', "calling unsafe word 'puts'"),
        (": safe ( -- ) worker ; unsafe : worker ( -- ) ;", "calling unsafe word 'worker'"),
        ("unsafe : worker ( -- ) ; worker", "calling unsafe word 'worker'"),
        ("unsafe variable value", "expected ':'"),
    )
    for source, error in cases:
        run(UNSAFE, "--lang=tforth", "-e", source, expected=1, error=error)
    run(UNSAFE, "--lang=tforth", "-e", "unsafe : main ( -- i64 ) safe worker ; "
        ": safe ( -- i64 ) 40 ; unsafe : worker ( i64 -- i64 ) 2 + ;", expected=42)
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        helper = root / "helper.tforth"
        helper.write_text("unsafe : worker ( -- i64 ) 42 ;\n")
        main = root / "main.tforth"
        main.write_text("include helper.tforth\nunsafe : main ( -- i64 ) worker ;\n")
        run(main, expected=1, error=f"{helper}:1: tforth: unsafe definitions require")
        run("-c", "-o", root / "main.o", main, expected=1, error="unsafe definitions require")
        run(UNSAFE, main, expected=42)
        main.write_text("include helper.tforth\n: main ( -- i64 ) worker ;\n")
        run(UNSAFE, main, expected=1, error="calling unsafe word 'worker'")
        run("--link", EXAMPLES / "c_interop.tforth", expected=1, error="raw extern declarations require")


def test_repl():
    for no_opt in (False, True):
        run(REPL, input_text=REPL_INPUT, stdout=REPL_OUTPUT, no_opt=no_opt)
        run(REPL, input_text="21\t+21 + . -9223372036854775808 . 17 .",
            stdout=REPL_BANNER + "42\n-9223372036854775808\n17\n", no_opt=no_opt)
        run(REPL, input_text="1x 9223372036854775808x + 9223372036854775808 -9223372036854775809 "
            + "x" * 21 + " 9223372036854775807 1 + .",
            stdout=REPL_BANNER + "Unknown word\nUnknown word\nStack underflow\nInteger out of range\n"
            "Integer out of range\nToken too long\n-9223372036854775808\n", no_opt=no_opt)
        run(REPL, input_text="1 " * 64 + '2 DUP ." Full stack" CR .',
            stdout=REPL_BANNER + "Stack full\nStack full\nFull stack\n1\n", no_opt=no_opt)
        run(REPL, input_text='65 eMiT SpAcE 2 SPACES ."  café \\ 100% (Mixed Case)"cR ." "CR',
            stdout=REPL_BANNER + "A    café \\ 100% (Mixed Case)\n\n", no_opt=no_opt)
        run(REPL, input_text='." no closing quote\r\nCR ." \n." ends at EOF',
            stdout=REPL_BANNER + "no closing quote\nends at EOF", no_opt=no_opt)
        run(REPL, input_text="EMIT SPACES -1 EMIT . 256 EMIT . -2 SPACES 42 .",
            stdout=REPL_BANNER + "Stack underflow\nStack underflow\nByte out of range\n-1\n"
            "Byte out of range\n256\n42\n", no_opt=no_opt)
        run(REPL, input_text='TYPE 0 0 TYPE DROP DROP S" "TYPE CR S" café" TYPE CR '
            'S" abc" 1 - TYPE CR S" x" 1 + TYPE . DROP',
            stdout=REPL_BANNER + "Stack underflow\nInvalid string range\n\ncafé\nab\n"
            "Invalid string range\n2\n", no_opt=no_opt)
        run(REPL, input_text='S" Old" S" Middle" S" New" TYPE SPACE TYPE CR TYPE DROP DROP',
            stdout=REPL_BANNER + "New Middle\nInvalid string range\n", no_opt=no_opt)
        run(REPL, input_text='S" First" S" Second" S" ' + "x" * 4097 + '"TYPE SPACE TYPE CR '
            'S" ' + "y" * 4096 + '" 4095 - TYPE CR',
            stdout=REPL_BANNER + "String too long\nSecond First\ny\n", no_opt=no_opt)
        run(REPL, input_text="1 " * 62 + 'S" Fits" TYPE CR 7 S" too full" .',
            stdout=REPL_BANNER + "Fits\nStack full\n7\n", no_opt=no_opt)


def test_console_and_files():
    console = (': print_char ( -- ) [char] ; emit ; '
               'char X emit 2 spaces print_char cr key . '
               '16 bytes-new borrow-mut 16 accept swap borrow rot type drop cr key .')
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        path = root / "data.txt"
        script = root / "files.tforth"
        script.write_text(f'S" {path}" w/o create-file . S" alpha" rot write-line . '
                          'S" beta" rot write-file . flush-file . file-position . . close-file . '
                          f'S" {path}" w/o open-file . close-file . '
                          f'S" {path}" r/o open-file . file-size . . >r '
                          '8 bytes-new borrow-mut 8 r> read-line . if . else drop then >r '
                          'borrow 5 type cr drop '
                          '6 r> reposition-file . >r '
                          '8 bytes-new borrow-mut 8 r> read-file . swap close-file . '
                          'swap borrow rot type cr drop')
        expected = "0\n0\n0\n0\n0\n10\n0\n0\n0\n0\n0\n10\n0\n5\nalpha\n0\n0\n0\nbeta\n"
        for no_opt in (False, True):
            run("--lang=tforth", "-e", console, input_text="Zhello\n",
                stdout="X  ;\n90\nhello\n-1\n", no_opt=no_opt)
            run(script, stdout=expected, no_opt=no_opt)
            assert path.read_bytes() == b"alpha\nbeta"
            run("--lang=tforth", "-e", f'S" {root / "missing"}" r/o open-file . close-file .',
                stdout="-1\n-1\n", no_opt=no_opt)
            run("--lang=tforth", "-e", r'S\" nul\zname" r/o open-file . drop',
                stdout="-1\n", no_opt=no_opt)
        if platform.machine() in ("arm64", "aarch64"):
            binary = root / "files"
            run("-o", binary, script)
            run(program=binary, stdout=expected)


def test_source_loading():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory).resolve()
        nested = root / "nested"
        nested.mkdir()
        script = root / "main.tforth"
        part = nested / "part.tforth"
        words = nested / "some words.tforth"
        piece = nested / "piece.tforth"
        words.write_text(": twice ( i64 -- i64 ) 2 * ;\n")
        part.write_text('require "some words.tforth"\n21\n')
        piece.write_text("1 +\n")
        script.write_text('include nested/part.tforth\n'
                          'S" nested/../nested/some words.tforth" required\n'
                          'twice . 40\ninclude nested/piece.tforth\n'
                          'S" nested/piece.tforth" included\n.\n')
        for no_opt in (False, True):
            run(script, stdout="42\n42\n", no_opt=no_opt)
        if platform.machine() in ("arm64", "aarch64"):
            binary = root / "app"
            run("-o", binary, script)
            run(program=binary, stdout="42\n42\n")

        script.write_text('include nested/sibling.tforth\n')
        sibling = nested / "sibling.tforth"
        sibling.write_text('require ../main.tforth\n7 .\n')
        run(script, stdout="7\n")
        sibling.write_text('include ../main.tforth\n')
        run(script, expected=1, error=f"{sibling}:1: tforth: recursive include")
        sibling.write_text("\nmissing .\n")
        run(script, expected=1, error=f"{sibling}:2: tforth: unknown word 'missing'")
        sibling.write_text(": broken ( -- )\nmissing ;\n")
        run(script, expected=1, error=f"{sibling}:2: tforth: unknown word 'missing'")
        sibling.write_text("include missing.tforth\n")
        run(script, expected=1, error=f"{sibling}:1: tforth: cannot resolve source")
        run("--lang=tforth", "-e", ': bad ( -- ) include no.tforth ;',
            expected=1, error="source loading is only allowed at file scope")


def test_file_management():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory).resolve()
        first = root / "first"
        second = root / "renamed"
        script = root / "manage.tforth"
        script.write_text(f'S" {first}" file-status . drop\n'
                          f'S" {first}" r/w create-file . S" abcdef" rot write-file . '
                          '2 swap resize-file . file-size . . close-file .\n'
                          f'S" {first}" S" {second}" rename-file .\n'
                          f'S" {first}" file-status . drop S" {second}" file-status . .\n'
                          f'S" {second}" r/o open-file . 1 swap resize-file . close-file .\n'
                          f'S" {second}" delete-file . S" {second}" file-status . drop\n')
        expected = "-1\n0\n0\n0\n0\n2\n0\n0\n-1\n0\n0\n0\n-1\n0\n0\n-1\n"
        for no_opt in (False, True):
            run(script, stdout=expected, no_opt=no_opt)
            assert not first.exists() and not second.exists()
        if platform.machine() in ("arm64", "aarch64"):
            binary = root / "manage"
            run("-o", binary, script)
            run(program=binary, stdout=expected)


def test_library():
    lib = ctypes.CDLL(str(LIBRARY))
    lib.cf_compile.argtypes = [ctypes.c_char_p]
    lib.cf_compile.restype = ctypes.c_int
    lib.cf_compile_typed_forth.argtypes = [ctypes.c_char_p]
    lib.cf_compile_typed_forth.restype = ctypes.c_int
    lib.cf_compile_typed_forth_unsafe.argtypes = [ctypes.c_char_p]
    lib.cf_compile_typed_forth_unsafe.restype = ctypes.c_int
    lib.cf_last_error.restype = ctypes.c_char_p
    lib.cf_add_symbol.argtypes = [ctypes.c_char_p, ctypes.c_void_p]
    lib.cf_add_symbol.restype = ctypes.c_int
    lib.cf_get_fn.argtypes = [ctypes.c_char_p]
    lib.cf_get_fn.restype = ctypes.c_void_p

    assert lib.cf_compile_typed_forth(SUM_EXAMPLE.read_bytes()) == 0, lib.cf_last_error()
    address = lib.cf_get_fn(b"sum_slice")
    assert address
    sum_slice = ctypes.CFUNCTYPE(I64, ctypes.POINTER(I64), I64)(address)
    assert sum_slice((I64 * 4)(4, -7, 9, 36), 4) == 42
    assert sum_slice(None, 0) == 0
    assert lib.cf_compile_typed_forth(b": bad ( -- ) 1 slice-new dup ;") == -1
    assert b"cannot copy an owned-slice" in lib.cf_last_error()
    assert lib.cf_compile_typed_forth(b": is_negative ( i64 -- bool ) 0 < ;") == 0, lib.cf_last_error()
    address = lib.cf_get_fn(b"is_negative")
    assert address
    is_negative = ctypes.CFUNCTYPE(ctypes.c_bool, I64)(address)
    assert is_negative(-1) and not is_negative(1)
    assert sum_slice((I64 * 1)(42), 1) == 42

    @ctypes.CFUNCTYPE(I64, ctypes.c_char_p, ctypes.c_int, ctypes.c_bool)
    def host_adjust(name, amount, enabled):
        return amount + 54 if name == b"tforth" and enabled else 0

    assert lib.cf_add_symbol(b"tforth_host_adjust", host_adjust) == 0
    source = b"""
        extern tforth_host_adjust ( cstr i32 bool -- i64 ) ;
        unsafe : invoke_host ( i64 -- i64 )
            i64>i32 true if "tforth" else "unknown" then swap true tforth_host_adjust
        ;
    """
    assert lib.cf_compile_typed_forth(source) == -1
    assert b"raw extern declarations require" in lib.cf_last_error()
    assert lib.cf_compile_typed_forth_unsafe(source) == 0, lib.cf_last_error()
    address = lib.cf_get_fn(b"invoke_host")
    assert address
    invoke_host = ctypes.CFUNCTYPE(I64, I64)(address)
    assert invoke_host(-12) == 42
    assert lib.cf_compile_typed_forth(source) == -1

    source = b": factory_for_host ( i64 -- owned-slice ) slice-new ; " \
             b": use_factory ( i64 -- i64 ) factory_for_host slice-len swap drop ;"
    assert lib.cf_compile_typed_forth(source) == 0, lib.cf_last_error()
    assert not lib.cf_get_fn(b"factory_for_host")
    use_factory = ctypes.CFUNCTYPE(I64, I64)(lib.cf_get_fn(b"use_factory"))
    assert use_factory(42) == 42

    source = b": internal_tail ( slice@src -- slice@src ) 1 1 slice-sub ; " \
             b": read_tail ( slice -- i64 ) internal_tail 0 slice@ swap drop ;"
    assert lib.cf_compile_typed_forth(source) == 0, lib.cf_last_error()
    assert not lib.cf_get_fn(b"internal_tail")
    read_tail = ctypes.CFUNCTYPE(I64, ctypes.POINTER(I64), I64)(lib.cf_get_fn(b"read_tail"))
    assert read_tail((I64 * 2)(0, 42), 2) == 42

    assert lib.cf_compile(b"long long ordinary_add(long long n) { return n + 1; }") == 0, lib.cf_last_error()
    address = lib.cf_get_fn(b"ordinary_add")
    assert address
    ordinary_add = ctypes.CFUNCTYPE(I64, I64)(address)
    assert ordinary_add((1 << 63) - 1) == -(1 << 63)

    test_json_library(lib)


def test_json_library(lib):
    assert lib.cf_compile_typed_forth(JSON.read_bytes()) == 0, lib.cf_last_error()

    def json_word(name, *extra):
        symbol = lib.cf_get_fn(name)
        assert symbol, name
        return ctypes.CFUNCTYPE(I64, ctypes.c_void_p, I64, I64, *extra)(symbol)

    parse = json_word(b"json_parse")
    skip = json_word(b"json_skip", I64)
    kind = json_word(b"json_kind", I64)
    valid = (
        b"true", b"false", b"null", b"  [] \r\n\t", b"{}", b"[0,-0,12,-12.5E+4,0.5e-2,1e99999]",
        b'{"a":[true,null,{}],"a":2}', b'""', b'"\\u0000\\uD834\\uDD1E"',
        b'"\\r\\n\\t\\b\\f\\/\\"\\\\"', '"¢€🙂\U0010ffff"'.encode(),
        b'[' * 128 + b'0' + b']' * 128,
    )
    invalid = (
        (b"", 0), (b" \n", 2), (b"[", 1), (b"[1,]", 3), (b'{"a" 0}', 5),
        (b'{"a":1,}', 7), (b"true false", 5), (b"trux", 3), (b"01", 1),
        (b"1.", 2), (b"1e+", 3), (b"-.1", 1), (b'"a\x00b"', 2), (b"true\x00", 4),
        (b'"\\x00"', 2), (b'"\\u12xz"', 5), (b'"\\udc00"', 3),
        (b'"\\ud800x"', 7), (b'"\\ud800\\u0041"', 9),
        (b'"\xf0\x80\x80\x80"', 2), (b'"\xed\xa0\x80"', 2), (b'"\xe2\x82', 3),
        (b'"\xff"', 1), (b'[' * 129 + b'0' + b']' * 129, 128),
    )
    cases = [(data, len(data)) for data in valid] + [
        (data, -offset - 1) for data, offset in invalid
    ]
    for data, expected in cases:
        # Use exactly the declared extent, including for embedded NUL bytes.
        storage = ctypes.create_string_buffer(data, len(data))
        assert parse(storage, len(data), len(data)) == expected, data
    assert parse(None, 0, 0) == -1
    assert parse(b"true", 4, 2) == -3

    data = b'  [true, {"x":0}]'
    size = len(data)
    assert skip(data, size, size, 0) == size
    assert skip(data, size, size, 3) == 7
    assert skip(data, size, size, 8) == size - 1
    assert skip(data, size, size, -1) == -1
    assert kind(data, size, size, 0) == 6
    assert kind(data, size, size, 3) == 3
    assert kind(data, size, size, 8) == 7
    assert kind(data, size, size, size) == 0

    if gforth := shutil.which("gforth"):
        with tempfile.TemporaryDirectory() as directory:
            fixture = Path(directory) / "json_cases.fs"
            definitions = []
            for index, (data, _) in enumerate(cases):
                name = f"json_case_{index}"
                definitions.append(f"create {name}")
                definitions.extend(
                    " ".join(f"{byte} c," for byte in data[start:start + 32])
                    for start in range(0, len(data), 32)
                )
                definitions.append(f"{name} {len(data)} json_parse .")
            fixture.write_text("\n".join(definitions) + "\n")
            result = run(JSON, fixture, "-e", "bye", program=gforth)
            assert [int(value) for value in result.stdout.split()] == [expected for _, expected in cases]


def test_native_output():
    if platform.machine() not in ("arm64", "aarch64"):
        return
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        binary = root / "sum"
        shuffle = ": shuffle ( i64 i64 -- i64 ) swap >r 5 wrap+ r> wrap- ;"
        for no_opt in (False, True):
            result = run("-c", "--netlist", "--lang=tforth", "-o", root / "shuffle.o",
                         "-e", shuffle, no_opt=no_opt)
            assert "spills=0 stack=0B" in result.stderr, result.stderr
            assert "BREAKPOINT" not in result.stderr and "EXTERN_CALL" not in result.stderr, result.stderr
        for name, stdout in EXAMPLE_OUTPUTS.items():
            flags = (UNSAFE,) if name in UNSAFE_EXAMPLES else ()
            run(*flags, "-o", binary, EXAMPLES / name)
            run(program=binary, stdout=stdout)
        run("--exe", "-o", binary, REPL)
        run(program=binary, input_text=REPL_INPUT, stdout=REPL_OUTPUT)
        run(UNSAFE, "-o", binary, *STDLIB_INPUTS)
        run(program=binary, stdout=STDLIB_OUTPUT)
        run(UNSAFE, "--gc-functions", "-o", binary, JSON_DEMO, JSON)
        run(program=binary, stdout="-12.5e+4\n")
        if sys.platform in ("darwin", "linux"):
            run(UNSAFE, "--gc-functions", "-o", binary, *STDLIB_INPUTS, no_opt=True)
            run(program=binary, stdout=STDLIB_OUTPUT)
        for no_opt in (False, True):
            run("--lang=tforth", "-o", binary, "-e", 'C" hello café" count S" café" search '
                'if string-new S" !" string-append borrow type drop else 2drop then cr',
                no_opt=no_opt)
            run(program=binary, stdout="café!\n")
            run("--lang=tforth", "-o", binary, "-e", "2variable pair 3 4 pair 2! pair 2@ + . "
                "1 bytes-new borrow-mut 'Y' swap c! borrow bytes-len type drop",
                no_opt=no_opt)
            run(program=binary, stdout="7\nY")
            run("--lang=tforth", "-o", binary, "-e", "variable n 42 n ! n @ .", no_opt=no_opt)
            run(program=binary, stdout="42\n")
            run("--lang=tforth", "-o", binary, "-e", "2 0 do 65 i + emit loop space 41 1+ .",
                no_opt=no_opt)
            run(program=binary, stdout="AB 42\n")
            run("--lang=tforth", "-o", binary, "-e", "21 2 * .", no_opt=no_opt)
            run(program=binary, stdout="42\n")
            run("--lang=tforth", "-o", binary, "-e",
                ": main ( -- i64 ) 9223372036854775807 1 + drop 0 ;", no_opt=no_opt)
            run(program=binary, expected=-signal.SIGTRAP, error="signed integer overflow")

        words = root / "words.tforth"
        words.write_text(SUM_EXAMPLE.read_text().split(": main")[0])
        main = root / "main.c"
        main.write_text("""
            extern long long sum_slice(const long long *, long long);
            int main(void) {
                long long data[] = {7, 15, 20};
                return sum_slice(data, 3) != 42;
            }
        """)
        run("--link", main, words)
        obj = root / "words.o"
        run("-c", "-o", obj, words)
        run("-o", binary, main, obj)
        run(program=binary)
        run("-o", binary, main, words)
        run(program=binary)

        caller = root / "caller.tforth"
        caller.write_text('''
            extern c_adjust ( cstr i32 -- i64 ) ;
            unsafe : main ( -- i64 ) "tforth" -12 i64>i32 c_adjust . 0 ;
        ''')
        helper = root / "helper.c"
        helper.write_text("""
            long long c_adjust(const char *text, int delta) {
                return text[0] == 't' ? 54LL + delta : 0;
            }
        """)
        run(UNSAFE, "--link", caller, helper, stdout="42\n")
        run(UNSAFE, "-o", binary, caller, helper)
        run(program=binary, stdout="42\n")


def test_abi_guards():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        words = root / "guards.tforth"
        words.write_text("""
            extern mark_entered ( -- ) ;

            unsafe : inspect ( slice -- i64 )
                mark_entered slice-len swap drop
            ;
            unsafe : consume ( owned-slice slice -- i64 )
                mark_entered drop drop 0
            ;
            unsafe : consume_two ( owned-slice owned-slice -- i64 )
                mark_entered drop drop 0
            ;
            unsafe : share ( slice slice -- i64 )
                mark_entered drop drop 0
            ;
            unsafe : inspect_text ( cstr -- i64 )
                mark_entered drop 0
            ;
            unsafe : print_bytes ( c-addr i64 -- i64 )
                mark_entered type 0
            ;
            unsafe : print_utf8 ( str -- i64 )
                mark_entered type 0
            ;
            unsafe : consume_with_bytes ( owned-slice c-addr -- i64 )
                mark_entered drop drop 0
            ;
        """)
        caller = root / "caller.c"
        caller.write_text(r"""
            #include <stdint.h>
            #include <stdio.h>
            #include <stdlib.h>

            extern long long inspect(const long long *, long long);
            extern long long consume(long long *, long long, const long long *, long long);
            extern long long consume_two(long long *, long long, long long *, long long);
            extern long long share(const long long *, long long, const long long *, long long);
            extern long long inspect_text(const char *);
            extern long long print_bytes(const char *, long long, long long);
            extern long long print_utf8(const char *, long long);
            extern long long consume_with_bytes(long long *, long long, const char *, long long);

            void mark_entered(void) { fputs("entered\n", stderr); }

            int main(int argc, char **argv) {
                long long data[2] = {0, 0};
                const char text[] = {'a', 0, 'b'};
                const char invalid[] = {(char)0xed, (char)0xa0, (char)0x80};
                switch (argv[1][0]) {
                case 'n': return inspect(0, 1);
                case 'l': return inspect(data, -1);
                case 'm': return inspect((const long long *)((const char *)data + 1), 1);
                case 'e': return inspect(data, 1152921504606846976LL);
                case 'w': return inspect((const long long *)(uintptr_t)~7ULL, 1);
                case 'a': return consume(data, 2, data + 1, 1);
                case 'd': return consume_two(data, 0, data, 0);
                case 's': return inspect_text(0);
                case 'b': return print_bytes(text, 3, 3);
                case 't': return print_utf8(text, 3);
                case 'u': return print_utf8(invalid, 3);
                case 'p': return print_bytes(0, 1, 0);
                case 'q': return print_bytes(text, -1, 0);
                case 'o': return consume_with_bytes(data, 2, (const char *)data + 1, 1);
                default:
                    return inspect(0, 0) || inspect(data, 2) != 2 || share(data, 2, data + 1, 1) ||
                           consume(calloc(2, sizeof(long long)), 2, data, 2) || inspect_text("ok") ||
                           print_bytes(0, 0, 0);
                }
            }
        """)
        for no_opt in (False, True):
            args = (UNSAFE, "--link", caller, words, "--")
            run(*args, "valid", error="entered", no_opt=no_opt)
            run(*args, "bytes", stdout="a\0b", no_opt=no_opt)
            run(*args, "text", stdout="a\0b", no_opt=no_opt)
            for mode in "nlmewadspqou":
                result = run(*args, mode, expected=-signal.SIGABRT, no_opt=no_opt)
                assert "entered" not in result.stderr, result
            if platform.machine() in ("arm64", "aarch64"):
                binary = root / "guards"
                run(UNSAFE, "-o", binary, caller, words, no_opt=no_opt)
                run("valid", program=binary, error="entered")
                run("bytes", program=binary, stdout="a\0b")
                run("text", program=binary, stdout="a\0b")
                for mode in "nlmewadspqou":
                    result = run(mode, program=binary, expected=-signal.SIGABRT)
                    assert "entered" not in result.stderr, result


def test_wasm_arithmetic():
    node = shutil.which("node")
    if not node:
        return
    source = """
        : add ( i64 i64 -- i64 ) + ;
        : product ( i64 i64 -- i64 ) * ;
        : quotient ( i64 i64 -- i64 ) / ;
        : narrow ( i64 -- i32 ) i64>i32 ;
        : increment ( i64 -- i64 ) 1+ ;
        : decrement ( i64 -- i64 ) 1- ;
        : wrapadd ( i64 i64 -- i64 ) wrap+ ;
        : wrapsub ( i64 i64 -- i64 ) wrap- ;
        : wrapmul ( i64 i64 -- i64 ) wrap* ;
        : sum_indices ( i64 -- i64 ) 0 swap 0 ?do i + loop ;
        : choose ( i64 -- i64 ) case 1 of 42 endof 0 swap endcase ;
    """
    script = """
        const bytes = require('fs').readFileSync(process.argv[1]);
        const { add, product, quotient, narrow, increment, decrement, wrapadd, wrapsub, wrapmul,
                sum_indices, choose } =
            new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports;
        if (add(20n, 22n) !== 42n || product(6n, 7n) !== 42n ||
            quotient(84n, 2n) !== 42n || narrow(42n) !== 42n ||
            increment(41n) !== 42n || decrement(43n) !== 42n) throw new Error('wrong arithmetic result');
        if (sum_indices(0n) !== 0n || sum_indices(5n) !== 10n ||
            choose(1n) !== 42n || choose(2n) !== 0n) throw new Error('wrong control flow result');
        const min = -(1n << 63n), max = (1n << 63n) - 1n;
        for (const a of [min, min + 1n, -5n, -1n, 0n, 1n, 5n, max - 1n, max]) {
            for (const b of [min, min + 1n, -5n, -1n, 0n, 1n, 5n, max - 1n, max]) {
                if (wrapadd(a, b) !== BigInt.asIntN(64, a + b) ||
                    wrapsub(a, b) !== BigInt.asIntN(64, a - b) ||
                    wrapmul(a, b) !== BigInt.asIntN(64, a * b)) throw new Error('wrong wrapping result');
            }
        }
        for (const fail of [() => add(9223372036854775807n, 1n), () => product(3037000500n, 3037000500n),
                            () => quotient(1n, 0n), () => narrow(2147483648n),
                            () => increment(9223372036854775807n), () => decrement(-9223372036854775808n)]) {
            try { fail(); } catch (error) {
                if (error instanceof WebAssembly.RuntimeError) continue;
                throw error;
            }
            throw new Error('arithmetic did not trap');
        }
    """
    with tempfile.TemporaryDirectory() as directory:
        module = Path(directory) / "arithmetic.wasm"
        for no_opt in (False, True):
            run("--wasm", "--lang=tforth", "-o", module, "-e", source, no_opt=no_opt)
            run("-e", script, module, program=node)


def test_direct_scalar():
    loop = """
        : rotate_values ( i64 i64 i64 -- i64 )
            begin dup 0 > while 1 wrap- >r swap r> repeat drop drop
        ;
    """
    words = loop + """
        : branch_value ( i64 bool -- i64 ) if 1 wrap+ else 1 wrap- then 2 wrap* ;
        : rotate_saved ( i64 i64 i64 -- i64 )
            -rot 2>r begin dup 0 > while 1 wrap- 2r> swap 2>r repeat drop 2r> drop
        ;
        : escape ( bool -- i64 ) if 42 exit else 19 exit then ;
        : call_forward ( i32 -- i64 ) i32>i64 count_three ;
        : count_three ( i64 -- i64 ) dup 0 > if 1- recurse 3 wrap+ else drop 0 then ;
        : wide ( i64 -- i64 ) i64>i32 i32>i64 ;
        : checked_product ( i64 i64 -- i64 ) * ;
    """
    caller_source = """
        extern long long branch_value(long long, _Bool);
        extern long long rotate_values(long long, long long, long long);
        extern long long rotate_saved(long long, long long, long long);
        extern long long escape(_Bool);
        extern long long call_forward(int);
        extern long long wide(long long);
        int main(void) {
            for (int i = -1; i < 12; i++) {
                long long expected = i > 0 && (i & 1) ? 42 : -17;
                if (rotate_values(-17, 42, i) != expected || rotate_saved(-17, 42, i) != expected) return 1;
            }
            return branch_value(22, 0) != 42 || branch_value(20, 1) != 42 ||
                escape(1) != 42 || escape(0) != 19 || call_forward(14) != 42 ||
                call_forward(-1) != 0 || wide(-2147483648LL) != -2147483648LL;
        }
    """
    direct = "--tforth-direct"
    x64 = platform.machine().lower() in ("x86_64", "amd64")
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        source = root / "scalar.tforth"
        source.write_text(words)
        caller = root / "caller.c"
        caller.write_text(caller_source)
        binary = root / "scalar"
        obj = root / "scalar.o"
        for no_opt in (False, True):
            for flags in ((), (direct,)):
                run(*flags, "-c", "--netlist", "-o", obj, source, no_opt=no_opt)
                if flags:
                    result = run(*flags, "--lang=tforth", "-e", ": main ( -- i64 )\n"
                                 "9223372036854775807 1 + ;", no_opt=no_opt,
                                 expected=-signal.SIGTRAP, error="signed integer overflow in main at line 2")
                    assert "integer conversion out of range" not in result.stderr
                run("-o", binary, caller, obj)
                run(program=binary)
                run(*flags, "--link", caller, source, no_opt=no_opt)
            result = run(direct, "--lang=tforth", "-c", "--netlist", "-o", obj,
                         "-e", loop, no_opt=no_opt)
            # The unoptimized x86-64 lowering can spill one temporary.
            spill_counts = (0, 1) if x64 and no_opt else (0,)
            assert any(f"spills={count} stack=0B" in result.stderr for count in spill_counts), result.stderr
            run(direct, "--exe", "--lang=tforth", "-o", binary, "-e",
                words + ": main ( -- i64 ) 17 42 3 rotate_values ;", no_opt=no_opt)
            run(program=binary, expected=42)

        for source_text, error in (
            (": f ( bool -- i64 ) if 1 then ;", "stack depth differs at 'then'"),
            (": f ( i64 -- i64 ) begin dup 0 > while drop repeat ;", "stack depth differs at 'repeat'"),
            (": f ( -- ) 1 >r ;", "return stack must be empty"),
            (": f ( -- ) 1 bytes-new drop ;", "outside the direct compilation subset"),
        ):
            run(direct, "--lang=tforth", "-e", source_text, expected=1, error=error)

        node = shutil.which("node")
        if node:
            script = """
                const bytes = require('fs').readFileSync(process.argv[1]);
                const f = new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports;
                if (f.rotate_values(17n, 42n, 9n) !== 42n || f.rotate_saved(17n, 42n, 8n) !== 17n ||
                    f.branch_value(20n, 1n) !== 42n || f.branch_value(22n, 0n) !== 42n ||
                    f.call_forward(14n) !== 42n || f.wide(-2147483648n) !== -2147483648n)
                    throw new Error('wrong scalar result');
                for (const fail of [() => f.checked_product(3037000500n, 3037000500n), () => f.wide(2147483648n)]) {
                    try { fail(); } catch (error) {
                        if (error instanceof WebAssembly.RuntimeError) continue;
                        throw error;
                    }
                    throw new Error('scalar operation did not trap');
                }
            """
            module = root / "scalar.wasm"
            for no_opt in (False, True):
                run(direct, "--wasm", "-o", module, source, no_opt=no_opt)
                run("-e", script, module, program=node)


def test_loop_owner_replacement():
    replace = """
        : replace_loop ( i64 -- i64 )
            1 slice-new swap
            begin dup 0 > while
                1- >r
                borrow slice-len drop drop
                drop r@ 42 + slice-new r>
            repeat
            drop slice-len swap drop
        ;
        : replace_saved ( i64 -- i64 )
            1 slice-new >r
            begin dup 0 > while
                1- r> drop dup 42 + slice-new >r
            repeat
            drop r> slice-len swap drop
        ;
        : main ( -- i64 ) 4 replace_loop 42 = 4 replace_saved 42 = and if 42 else 1 then ;
    """
    rejects = (
        ("1 slice-new 1 begin dup 0 > while 1- >r borrow >r drop "
         "1 slice-new r> drop r> repeat 2drop 0", "with a live borrow"),
        ("1 slice-new borrow >r 1 begin dup 0 > while 1- swap r> drop drop "
         "2 slice-new borrow >r swap repeat 2drop r> drop 0", "ownership differs at 'repeat'"),
        ("1 slice-new 2 slice-new 1 begin dup 0 > while 1- >r swap r> repeat drop 2drop 0",
         "ownership differs at 'repeat'"),
    )
    with tempfile.TemporaryDirectory() as directory:
        binary = Path(directory) / "owner"
        for no_opt in (False, True):
            for flags in ((), ("--tforth-direct",)):
                args = (*flags, "--lang=tforth")
                run(*args, "-e", replace, expected=42, no_opt=no_opt)
                run(*args, "--exe", "-o", binary, "-e", replace, no_opt=no_opt)
                run(program=binary, expected=42)
                for body, error in rejects:
                    run(*args, "-e", f": main ( -- i64 ) {body} ;", expected=1, error=error, no_opt=no_opt)
                for length in (-1, 1 << 60):
                    run(*args, "-e", f": main ( -- i64 ) {length} slice-new drop 0 ;",
                        expected=-signal.SIGABRT, no_opt=no_opt)


def test_branch_owner_join():
    words = """
        : selected ( bool -- i64 )
            if 42 slice-new else 17 slice-new then
            borrow slice-len swap drop swap drop
        ;
        : selected_saved ( bool -- i64 )
            if 42 slice-new >r else 17 slice-new >r then
            r> slice-len swap drop
        ;
        : main ( -- i64 )
            true selected 42 = false selected 17 = and
            true selected_saved 42 = and false selected_saved 17 = and
            if 42 else 1 then
        ;
    """
    rejected = (
        "true if 1 slice-new borrow else 2 slice-new borrow then 2drop 0",
        "true if 1 slice-new borrow >r else 2 slice-new borrow >r then r> 2drop 0",
        "1 slice-new 2 slice-new true if swap then 2drop 0",
    )
    with tempfile.TemporaryDirectory() as directory:
        binary = Path(directory) / "branch-owner"
        for no_opt in (False, True):
            for flags in ((), ("--tforth-direct",)):
                args = (*flags, "--lang=tforth")
                run(*args, "-e", words, expected=42, no_opt=no_opt)
                run(*args, "--exe", "-o", binary, "-e", words, no_opt=no_opt)
                run(program=binary, expected=42)
                for body in rejected:
                    run(*args, "-e", f": main ( -- i64 ) {body} ;", expected=1,
                        error="ownership differs at 'then'", no_opt=no_opt)


def test_owned_slice_result():
    words = """
        : measure ( i64 -- i64 )
            make_slice transfer borrow slice-len swap drop swap drop
        ;
        : make_slice ( i64 -- owned-slice )
            dup 0 < if drop 0 slice-new exit then slice-new
        ;
        : transfer ( owned-slice -- owned-slice ) ;
        : descend ( i64 -- owned-slice )
            dup 0 > if 1- recurse exit then drop 42 slice-new
        ;
    """
    main = """
        : main ( -- i64 )
            1 make_slice borrow >r 2 make_slice drop r> 2drop
            -1 measure 0 = 5 measure 5 = and
            2 descend slice-len swap drop 42 = and if 42 else 1 then
        ;
    """
    rejected = (
        (": lost ( -- owned-slice ) 1 slice-new 2 slice-new ;", "leaves 2 stack values, expected 1"),
        (": lost ( -- owned-slice ) 1 slice-new 2 slice-new exit ;", "leaves 2 stack values, expected 1"),
        (": escapes ( -- owned-slice ) 1 slice-new borrow >r exit ;", "return stack must be empty"),
        (": escapes ( -- owned-slice ) 1 slice-new borrow swap drop ;", "with a live borrow"),
    )
    # The in-process linker lets these counters stand in for the allocator
    # for the compiled unit, independently of the compiler's own allocations.
    allocator = """
        static long long buffers[4][64];
        static int created, freed, invalid, released[4];
        void *calloc(unsigned long long length, unsigned long long size) {
            if (created >= 4 || length > 64 || size != 8) { invalid = 1; return 0; }
            return buffers[created++];
        }
        void free(void *value) {
            if (!value) return;
            for (int i = 0; i < created; i++) {
                if (value == buffers[i]) {
                    if (released[i]) invalid = 1;
                    released[i] = 1;
                    freed++;
                    return;
                }
            }
            invalid = 1;
        }
        extern long long measure(long long);
        int main(void) {
            if (measure(5) != 5 || measure(7) != 7 || measure(-2) != 0) return 1;
            return invalid || created != 2 || freed != 2;
        }
    """
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        binary = root / "owned-result"
        library = root / "owned.tforth"
        caller = root / "allocator.c"
        library.write_text(words)
        caller.write_text(allocator)
        for no_opt in (False, True):
            for flags in ((), ("--tforth-direct",)):
                args = (*flags, "--lang=tforth")
                run(*args, "-e", words + main, expected=42, no_opt=no_opt)
                run(*args, "--exe", "-o", binary, "-e", words + main, no_opt=no_opt)
                run(program=binary, expected=42)
                run(*flags, "--link", caller, library, no_opt=no_opt)
                for source, error in rejected:
                    run(*args, "-e", source, expected=1, error=error, no_opt=no_opt)
                run(UNSAFE, *args, "-e", "extern make_slice ( i64 -- owned-slice ) ;", expected=1,
                    error="extern declarations cannot return an owned-slice", no_opt=no_opt)


def test_direct_integer():
    words = """
        : quo ( i64 i64 -- i64 ) / ;
        : rem ( i64 i64 -- i64 ) mod ;
        : divrem ( i64 i64 -- i64 ) /mod swap 10 * + ;
        : shift_left ( i64 i64 -- i64 ) lshift ;
        : shift_right ( i64 i64 -- i64 ) rshift ;
    """
    success = """
        -17 5 quo -3 = -17 5 rem -2 = and -17 5 divrem -23 = and
        1 63 shift_left -9223372036854775808 = and
        -1 63 shift_right 1 = and -1 0 shift_right -1 = and
        if 42 else 1 then
    """
    with tempfile.TemporaryDirectory() as directory:
        module = Path(directory) / "integer.wasm"
        node = shutil.which("node")
        for no_opt in (False, True):
            for flags in ((), ("--tforth-direct",)):
                args = (*flags, "--lang=tforth", "-e")
                run(*args, words + f": main ( -- i64 ) {success} ;", expected=42, no_opt=no_opt)
                for operation in ("quo", "rem", "divrem"):
                    run(*args, words + f": main ( -- i64 ) 7 0 {operation} ;",
                        expected=-signal.SIGTRAP, error="division by zero", no_opt=no_opt)
                    run(*args, words + f": main ( -- i64 ) -9223372036854775808 -1 {operation} ;",
                        expected=-signal.SIGTRAP, error="signed integer overflow", no_opt=no_opt)
                for operation in ("shift_left", "shift_right"):
                    for count in (-1, 64, 4294967296):
                        run(*args, words + f": main ( -- i64 ) 1 {count} {operation} ;",
                            expected=-signal.SIGABRT, no_opt=no_opt)
                run(*args, ": main ( -- i64 ) 1 64 lshift ;", expected=1, error="shift count out of range")
                if node:
                    run(*flags, "--wasm", "-o", module, "--lang=tforth", "-e", words, no_opt=no_opt)
                    run("-e", """
                        const bytes = require('fs').readFileSync(process.argv[1]);
                        const f = new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports;
                        if (f.quo(-17n, 5n) !== -3n || f.rem(-17n, 5n) !== -2n || f.divrem(-17n, 5n) !== -23n ||
                            f.shift_left(1n, 63n) !== -(1n << 63n) || f.shift_right(-1n, 63n) !== 1n)
                            throw new Error('wrong integer result');
                        for (const fail of [() => f.quo(1n, 0n), () => f.rem(-(1n << 63n), -1n),
                                            () => f.shift_left(1n, -1n), () => f.shift_right(1n, 64n)]) {
                            try { fail(); } catch (error) {
                                if (error instanceof WebAssembly.RuntimeError) continue;
                                throw error;
                            }
                            throw new Error('integer operation did not trap');
                        }
                    """, module, program=node)


def test_direct_slice_bounds():
    sum_word = SUM_EXAMPLE.read_text().split(": main", 1)[0]
    past_end = sum_word.replace("sum_slice", "past_end").replace("slice-len swap", "slice-len 1+ swap")
    words = sum_word + past_end + ": read_entry ( slice i64 -- i64 ) slice@ swap drop ;\n"
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        source = root / "slices.tforth"
        source.write_text(words)
        caller = root / "slices.c"
        caller.write_text("""
            extern long long sum_slice(const long long *, long long);
            extern long long past_end(const long long *, long long);
            extern long long read_entry(const long long *, long long, long long);
            int main(int argc, char **argv) {
                long long data[] = {7, 15, 20};
                long long overflow[] = {1, 9223372036854775807LL};
                if (argc > 1) {
                    switch (argv[1][0]) {
                        case 'h': return read_entry(data, 3, 3);
                        case 'l': return read_entry(data, 3, -1);
                        case 'p': return past_end(data, 3);
                        case 'n': return sum_slice(0, 1);
                        case 'a': return sum_slice(data, -1);
                        case 'o': return sum_slice(overflow, 2);
                    }
                }
                return sum_slice(data, 3) != 42 || sum_slice(data, 2) != 22 ||
                       sum_slice(data, 1) != 7 || sum_slice(0, 0) != 0 || read_entry(data, 3, 1) != 15;
            }
        """)
        binary = root / "slices"
        obj = root / "slices.o"
        for no_opt in (False, True):
            result = run("--tforth-direct", "-c", "--netlist", "-o", obj, source, no_opt=no_opt)
            summation = result.stderr.split("=== IP Core: sum_slice", 1)[1].split("=== IP Core:", 1)[0]
            other_index = result.stderr.split("=== IP Core: read_entry", 1)[1].split("=== IP Core:", 1)[0]
            assert "MEM_LD" in summation and "BREAKPOINT" in summation, summation
            assert summation.count("extern=abort") == (5 if no_opt else 4), summation
            assert other_index.count("extern=abort") == 5, other_index
            run("--tforth-direct", "--lang=tforth", "-e", sum_word +
                ": main ( -- i64 ) 4 slice-new borrow sum_slice swap drop ;", no_opt=no_opt)
            run("-o", binary, caller, obj)
            run(program=binary)
            for mode in "hlpna":
                run(mode, program=binary, expected=-signal.SIGABRT)
            run("o", program=binary, expected=-signal.SIGTRAP, error="signed integer overflow in sum_slice")
            run("--tforth-direct", "--link", caller, source, no_opt=no_opt)


def test_direct_slice_writes():
    sum_word = SUM_EXAMPLE.read_text().split(": main", 1)[0]
    words = sum_word + """
        : fill_owner ( -- i64 )
            3 slice-new 0 7 slice! 1 15 slice! 2 20 slice!
            borrow sum_slice swap drop
        ;
        : fill_view ( -- i64 )
            3 slice-new borrow-mut
            0 7 slice! 1 15 slice! 2 20 slice!
            >r r> 1 slice@ 15 = >r drop
            borrow sum_slice swap drop r> if exit then drop 1
        ;
        : main ( -- i64 ) fill_owner 42 = fill_view 42 = and if 42 else 1 then ;
    """
    rejected = (
        ("1 slice-new borrow 0 42 slice! 2drop 0", "requires an owned-slice or mut-slice"),
        ("1 slice-new borrow-mut dup 2drop drop 0", "cannot copy a mut-slice"),
        ("1 slice-new borrow-mut >r r@ drop r> 2drop 0", "cannot copy a mut-slice"),
        ("1 slice-new borrow-mut >r 0 42 slice! r> 2drop 0", "with a live borrow"),
        ("1 slice-new borrow-mut >r 0 slice@ drop r> 2drop 0", "with a live borrow"),
        ("1 slice-new borrow-mut >r borrow drop r> 2drop 0", "with a live borrow"),
        ("1 slice-new borrow-mut >r drop r> drop 0", "with a live borrow"),
    )
    with tempfile.TemporaryDirectory() as directory:
        binary = Path(directory) / "slice-writes"
        for no_opt in (False, True):
            for flags in ((), ("--tforth-direct",)):
                args = (*flags, "--lang=tforth")
                run(*args, "-e", words, expected=42, no_opt=no_opt)
                run(*args, "--exe", "-o", binary, "-e", words, no_opt=no_opt)
                run(program=binary, expected=42)
                for body, error in rejected:
                    run(*args, "-e", f": main ( -- i64 ) {body} ;", expected=1, error=error, no_opt=no_opt)
                for length, index in ((1, -1), (1, 1), (0, 0), (1, 1 << 32)):
                    for borrow, cleanup in (("", "drop"), ("borrow-mut", "2drop")):
                        body = f"{length} slice-new {borrow} {index} 42 slice! {cleanup} 0"
                        run(*args, "-e", f": main ( -- i64 ) {body} ;", expected=-signal.SIGABRT, no_opt=no_opt)


def test_shared_slice_last_use():
    programs = (
        # Read through a view on the data stack, then keep it only to discard it.
        ("1 slice-new borrow 0 slice@ drop swap 0 42 slice! swap drop 0 slice@ swap drop", 42),
        # A use on the other branch cannot keep this path's loan live.
        ("1 slice-new borrow >r true if 0 42 slice! else r> 0 slice@ drop >r then "
         "r> drop 0 slice@ swap drop", 42),
        # The back edge carries the view, but the next iteration never reads it.
        ("1 slice-new borrow >r 2 begin dup 0 > while >r 0 42 slice! r> 1 - repeat "
         "drop r> drop 0 slice@ swap drop", 42),
        # A use reached via the return stack and a call keeps the loan live.
        ("1 slice-new borrow dup >r drop 0 42 slice! r> use_view swap drop", 1),
        # A use at the join and a use in the next iteration both keep the loan live.
        ("1 slice-new borrow >r true if 0 42 slice! else then r> use_view swap drop", 1),
        ("1 slice-new borrow >r 2 begin dup 0 > while r> dup use_view drop >r 1 - "
         ">r 0 42 slice! r> repeat drop r> drop 0 slice@ swap drop", 1),
    )
    callee = ": use_view ( slice -- i64 ) 0 slice@ swap drop ;"
    for flags in ((), ("--tforth-direct",)):
        for body, result in programs:
            error = "with a live borrow" if result == 1 else ""
            run(*flags, "--lang=tforth", "-e", callee + f": main ( -- i64 ) {body} ;",
                expected=result, error=error)

    # Counted loop and CASE edges use the generated-C path.
    run("--lang=tforth", "-e", "1 slice-new borrow >r 2 0 do 0 42 slice! loop r> 0 slice@ drop 2drop",
        expected=1, error="with a live borrow")
    run("--lang=tforth", "-e", "1 slice-new borrow >r 1 case 1 of 0 42 slice! endof endcase "
        "r> 0 slice@ drop 2drop", expected=1, error="with a live borrow")


def test_borrowed_slice_result():
    words = (
        ": choose ( slice@src bool -- slice@src ) if 1 1 slice-sub exit then 2 1 slice-sub ; "
        ": forward ( slice@base -- slice@base ) true choose ; "
        ": empty_view ( slice@src -- slice@src ) slice-len 0 slice-sub ; "
    )
    main = (
        ": main ( -- i64 ) "
        "0 slice-new borrow empty_view slice-len >r 2drop r> "
        "3 slice-new 1 42 slice! borrow forward 0 slice@ swap drop swap drop + ;"
    )
    rejected = (
        (": wrong ( slice@src slice -- slice@src ) swap drop ;", "must come from its declared input"),
        (": wrong ( slice@src slice bool -- slice@src ) if swap drop exit then drop ;",
         "must come from its declared input"),
        (": wrong ( slice@src -- slice@src ) drop 1 slice-new borrow swap drop ;", "with a live borrow"),
        (": wrong ( slice@src -- slice@other ) ;", "unknown slice input 'other'"),
        (": wrong ( slice@src slice@src -- slice@src ) drop ;", "duplicate slice input lifetime"),
        (": main ( -- i64 ) 3 slice-new borrow forward swap drop drop 0 ;", "with a live borrow"),
        (": main ( -- i64 ) 3 slice-new borrow forward >r 1 42 slice! r> 0 slice@ drop 2drop 0 ;",
         "with a live borrow"),
    )
    for flags in ((), ("--tforth-direct",)):
        args = (*flags, "--lang=tforth")
        run(*args, "-e", words + main, expected=42)
        for source, error in rejected:
            run(*args, "-e", words + source, expected=1, error=error)
        for length, start, count in ((1, -1, 0), (1, 0, -1), (1, 1, 1), (1, 2, 0), (0, 0, 1),
                                     (1, 0, 9223372036854775807)):
            run(*args, "-e", f": main ( -- i64 ) {length} slice-new borrow {start} {count} slice-sub 2drop 0 ;",
                expected=-signal.SIGABRT)
    run("--lang=tforth", UNSAFE, "-e", "extern bad ( -- slice@src ) ;",
        expected=1, error="extern declarations cannot return a borrowed slice")


def test_split_mut():
    cases = (
        ("2 slice-new borrow-mut 1 split-mut 0 20 slice! swap 0 22 slice! 2drop "
         "0 slice@ >r 1 slice@ swap drop r> +", 42, ""),
        ("0 slice-new borrow-mut 0 split-mut 2drop slice-len swap drop", 0, ""),
        ("2 slice-new borrow-mut 2 split-mut drop 1 42 slice! drop 1 slice@ swap drop", 42, ""),
        ("2 slice-new borrow-mut 1 split-mut dup 2drop 2drop 0", 1, "cannot copy a mut-slice"),
        ("2 slice-new borrow-mut 1 split-mut 2>r drop 2r> 2drop 0", 1, "with a live borrow"),
        ("2 slice-new borrow 1 split-mut 2drop drop 0", 1, "expects mut-slice"),
        ("2 slice-new borrow-mut -1 split-mut 2drop drop 0", -signal.SIGABRT, ""),
        ("2 slice-new borrow-mut 3 split-mut 2drop drop 0", -signal.SIGABRT, ""),
    )
    for flags in ((), ("--tforth-direct",)):
        for no_opt in (False, True):
            for body, result, error in cases:
                run(*flags, "--lang=tforth", "-e", f": main ( -- i64 ) {body} ;",
                    expected=result, error=error, no_opt=no_opt)


def test_shared_slice_origins():
    helper = ": forward ( slice@input -- slice@input ) 0 1 slice-sub ; "
    select_view = "if borrow else swap borrow >r swap r> then"
    setup = "1 slice-new 0 20 slice! 1 slice-new 0 42 slice! "
    for flags in ((), ("--tforth-direct",)):
        for flag, result in (("true", 42), ("false", 20)):
            body = setup + flag + " " + select_view + " forward 0 slice@ swap drop >r 2drop r>"
            run(*flags, "--lang=tforth", "-e", helper + f": main ( -- i64 ) {body} ;", expected=result)
        for write in ("0 17 slice!", "swap 0 17 slice! swap"):
            body = setup + "true " + select_view + " forward >r " + write + " r> 0 slice@ drop drop 2drop 0"
            run(*flags, "--lang=tforth", "-e", helper + f": main ( -- i64 ) {body} ;",
                expected=1, error="with a live borrow")
        # A helper still has to return exactly its declared origin.
        bad = ": wrong ( slice@input slice bool -- slice@input ) if drop else swap drop then ;"
        run(*flags, "--lang=tforth", "-e", bad, expected=1, error="must come from its declared input")


def test_shared_reborrows():
    helper = ": first_cell ( slice@input -- slice@input ) 0 1 slice-sub ; "
    cases = (
        ("2 slice-new borrow-mut 1 split-mut reborrow >r swap 0 42 slice! "
         "swap r> drop 2drop 0 slice@ swap drop", 42, ""),
        ("1 slice-new borrow-mut reborrow first_cell drop 0 42 slice! drop 0 slice@ swap drop", 42, ""),
        ("1 slice-new borrow-mut reborrow first_cell >r 0 42 slice! r> 2drop drop 0", 1, "live reborrow"),
        ("1 slice-new borrow-mut reborrow >r 0 slice@ drop r> 2drop drop 0", 1, "live reborrow"),
        ("1 slice-new borrow-mut reborrow >r drop r> 2drop 0", 1, "live reborrow"),
        ("2 slice-new borrow-mut reborrow >r 1 split-mut r> drop 2drop drop 0", 1, "live reborrow"),
        ("1 slice-new borrow-mut reborrow dup >r drop 0 42 slice! r> 2drop drop 0", 1, "live reborrow"),
    )
    for flags in ((), ("--tforth-direct",)):
        for body, result, error in cases:
            run(*flags, "--lang=tforth", "-e", helper + f": main ( -- i64 ) {body} ;",
                expected=result, error=error)


def test_owned_slice_threads():
    worker = "thread-worker : fill ( owned-slice -- owned-slice ) 0 42 slice! ;\n"
    body = "1 slice-new spawn-thread fill if >r r> join-thread else 0 17 slice! then 0 slice@ swap drop"
    for source, error in (
        (worker + ": main ( -- i64 ) 1 slice-new spawn-thread fill if dup then 0 ;",
         "cannot copy a thread handle"),
        (worker + ": main ( -- i64 ) 1 slice-new spawn-thread fill if drop then 0 ;",
         "a thread handle must be joined"),
        (worker + ": main ( -- i64 ) 1 slice-new spawn-thread fill if >r 0 exit then 2drop 0 ;",
         "return stack must be empty"),
        (worker + ": main ( -- i64 ) 1 slice-new borrow >r spawn-thread fill if join-thread then r> 2drop 0 ;",
         "with a live borrow"),
        (worker.replace("0 42 slice!", "base @ drop"),
         "cannot access shared mutable state"),
        (worker.replace("0 42 slice!", "helper") + ": helper ( owned-slice -- owned-slice ) ;",
         "can call only verified thread workers"),
    ):
        args = ("--arch=arm64", "--lang=tforth", "--emit-only", "-e", source)
        run(*args, expected=1, error=error)
    if platform.machine() not in ("arm64", "aarch64"):
        return
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        path, obj, caller, binary = (root / name for name in ("worker.tforth", "worker.o", "main.c", "threads"))
        path.write_text(worker + f": run_worker ( -- i64 ) {body} ;")
        caller.write_text("""
            #include <dlfcn.h>
            #include <errno.h>
            #include <pthread.h>
            static int fail;
            int pthread_create(pthread_t *id, const pthread_attr_t *attr, void *(*entry)(void *), void *data) {
                if (fail) return EAGAIN;
                int (*create)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *) =
                    dlsym(RTLD_NEXT, "pthread_create");
                return create(id, attr, entry, data);
            }
            long long run_worker(void);
            int main(void) {
                if (run_worker() != 42) return 1;
                fail = 1;
                return run_worker() != 17;
            }
        """)
        for no_opt in (False, True):
            run("--lang=tforth", "-e", worker + f": main ( -- i64 ) {body} ;", expected=42, no_opt=no_opt)
            run("-c", "-o", obj, path, no_opt=no_opt)
            libs = ["-ldl"] if sys.platform == "linux" else []
            run(caller, obj, "-pthread", *libs, "-o", binary, program=os.environ.get("CC", "cc"))
            run(program=binary)


def test_owned_slice_tasks():
    worker = """
        task-word : fill_task ( owned-slice -- owned-slice )
            1 slice-new >r 20 task-yield
            r> drop 22 + 0 swap slice! task-yield
        ;
    """
    body = """
        1 slice-new task-start fill_task
        task-resume if drop 1 else
            task-resume if drop 2 else
                task-resume if 0 slice@ swap drop else task-cancel 3 then
            then
        then
    """
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        words, caller = root / "tasks.tforth", root / "allocator.c"
        words.write_text(worker + f": run_task ( -- i64 ) {body} ;" + """
            : cancel_initial ( -- i64 ) 1 slice-new task-start fill_task task-cancel 17 ;
            : cancel_pending ( -- i64 )
                1 slice-new task-start fill_task
                task-resume if drop 1 else task-cancel 17 then
            ;
        """)
        caller.write_text("""
            static long long blocks[8][16];
            static int created, freed, invalid, released[8];
            void *calloc(unsigned long long count, unsigned long long size) {
                if (created >= 8 || count * size > sizeof(blocks[0])) { invalid = 1; return 0; }
                return blocks[created++];
            }
            void free(void *ptr) {
                if (!ptr) return;
                for (int i = 0; i < created; i++) {
                    if (ptr != blocks[i]) continue;
                    if (released[i]) invalid = 1;
                    released[i] = 1;
                    freed++;
                    return;
                }
                invalid = 1;
            }
            extern long long run_task(void);
            extern long long cancel_initial(void);
            extern long long cancel_pending(void);
            int main(void) {
                if (cancel_initial() != 17 || freed != 2) return 1;
                if (cancel_pending() != 17 || freed != 5) return 2;
                if (run_task() != 42 || freed != 8) return 3;
                return invalid || created != freed;
            }
        """)
        for no_opt in (False, True):
            run("--lang=tforth", "-e", worker + f": main ( -- i64 ) {body} ;", expected=42, no_opt=no_opt)
            run("--link", caller, words, no_opt=no_opt)

    for source, error in (
        (worker + ": main ( -- i64 ) 1 slice-new task-start fill_task dup task-cancel task-cancel 0 ;",
         "cannot copy a task handle"),
        (worker + ": main ( -- i64 ) 1 slice-new task-start fill_task drop 0 ;",
         "a task handle must finish or be cancelled"),
        (worker + ": main ( -- i64 ) 1 slice-new borrow >r task-start fill_task task-cancel r> drop 0 ;",
         "with a live borrow"),
        (worker.replace("20 task-yield", "borrow task-yield drop 20"), "'slice' cannot cross task-yield"),
        (worker.replace("20 task-yield", "borrow-mut >r task-yield r> drop 20"),
         "'mut-slice' cannot cross task-yield"),
    ):
        run("--lang=tforth", "-e", source, expected=1, error=error)


def test_native_slice_safety_parity():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        words = root / "views.tforth"
        caller = root / "caller.c"
        obj, binary = root / "views.o", root / "caller"
        words.write_text(
            ": interior ( slice@src i64 i64 -- slice@src ) slice-sub ; "
            ": inspect_view ( slice i64 i64 bool -- i64 ) "
            ">r interior r> if 0 slice@ swap drop exit then slice-len swap drop ; "
            ": inspect_overlap ( slice slice -- i64 ) 0 slice@ swap drop >r "
            "0 slice@ swap drop r> + ;"
        )
        caller.write_text(r'''
            #include <stdint.h>

            extern long long inspect_view(const long long *, long long, long long, long long, _Bool);
            extern long long inspect_overlap(const long long *, long long, const long long *, long long);

            int main(int argc, char **argv) {
                long long data[] = {7, 35, 18};
                if (argc > 1) {
                    switch (argv[1][0]) {
                    case 'n': return inspect_view(0, 1, 0, 0, 0);
                    case 'l': return inspect_view(data, -1, 0, 0, 0);
                    case 'e': return inspect_view(data, INT64_MAX, 0, 0, 0);
                    case 'm': return inspect_view((const long long *)((const char *)data + 1), 0, 0, 0, 0);
                    case 'w': return inspect_view((const long long *)(uintptr_t)~7ULL, 1, 0, 0, 0);
                    case 's': return inspect_view(data, 3, 4, 0, 0);
                    case 'c': return inspect_view(data, 3, 1, 3, 0);
                    case 'i': return inspect_view(0, 0, 0, 0, 1);
                    }
                }
                return inspect_view(data, 3, 1, 1, 1) != 35 || inspect_overlap(data, 3, data + 1, 2) != 42 ||
                       inspect_view(data, 3, 3, 0, 0) != 0 || inspect_view(0, 0, 0, 0, 0) != 0;
            }
        ''')
        for no_opt in (False, True):
            for flags in ((), ("--tforth-direct",)):
                run(*flags, "-c", "-o", obj, words, no_opt=no_opt)
                run("-o", binary, caller, obj)
                run(program=binary)
                run(*flags, "--link", caller, words, no_opt=no_opt)
                for mode in "nlemwsci":
                    run(mode, program=binary, expected=-signal.SIGABRT)
                    run(*flags, "--link", caller, words, "--", mode, expected=-signal.SIGABRT, no_opt=no_opt)


if __name__ == "__main__":
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    test_cli()
    test_unsafe_words()
    test_repl()
    test_console_and_files()
    test_source_loading()
    test_file_management()
    test_library()
    test_native_output()
    test_abi_guards()
    test_wasm_arithmetic()
    test_direct_scalar()
    test_loop_owner_replacement()
    test_branch_owner_join()
    test_owned_slice_result()
    test_direct_integer()
    test_direct_slice_bounds()
    test_direct_slice_writes()
    test_shared_slice_last_use()
    test_borrowed_slice_result()
    test_split_mut()
    test_shared_slice_origins()
    test_shared_reborrows()
    test_owned_slice_threads()
    test_owned_slice_tasks()
    test_native_slice_safety_parity()
    print("Typed Forth CLI, ownership, native output, and WebAssembly checks passed")
