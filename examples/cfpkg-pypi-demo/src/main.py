import roman

def main():
    print(roman.toRoman(42))
    print(roman.toRoman(2026))
    print(roman.fromRoman("XLII"))
    print(roman.fromRoman("MMXXVI"))

def test_roman_conversions():
    assert roman.toRoman(42) == "XLII"
    assert roman.toRoman(2026) == "MMXXVI"
    assert roman.fromRoman("XLII") == 42
    assert roman.fromRoman("MMXXVI") == 2026

if __name__ == "__main__":
    main()
