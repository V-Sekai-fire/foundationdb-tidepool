// A small JSON reader for the two data files (data/core.json, data/game_data.json).
#pragma once
#include <cstdlib>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace gj {

struct Value {
	enum Kind { Null, Bool, Num, Str, Arr, Obj } kind = Null;
	bool b = false;
	double n = 0;
	std::string s;
	std::vector<Value> a;
	std::vector<std::pair<std::string, Value>> o;

	const Value& operator[](const std::string& k) const {
		for (auto& kv : o)
			if (kv.first == k)
				return kv.second;
		throw std::runtime_error("json: no key " + k);
	}
	const Value* get(const std::string& k) const {
		for (auto& kv : o)
			if (kv.first == k)
				return &kv.second;
		return nullptr;
	}
	bool is_null() const { return kind == Null; }
	double num() const { return n; }
	unsigned u() const { return (unsigned)n; }
	unsigned long long u64() const { return (unsigned long long)n; }
};

struct Parser {
	const char *p, *e;
	void ws() {
		while (p < e && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t'))
			p++;
	}
	[[noreturn]] void fail(const char* w) { throw std::runtime_error(std::string("json: ") + w); }
	Value parse() {
		ws();
		if (p >= e)
			fail("end of input");
		Value v;
		char c = *p;
		if (c == '{') {
			v.kind = Value::Obj;
			p++;
			ws();
			if (*p == '}') {
				p++;
				return v;
			}
			for (;;) {
				ws();
				Value k = parse();
				if (k.kind != Value::Str)
					fail("object key");
				ws();
				if (*p++ != ':')
					fail("expected :");
				v.o.emplace_back(k.s, parse());
				ws();
				if (*p == ',') {
					p++;
					continue;
				}
				if (*p++ != '}')
					fail("expected }");
				return v;
			}
		}
		if (c == '[') {
			v.kind = Value::Arr;
			p++;
			ws();
			if (*p == ']') {
				p++;
				return v;
			}
			for (;;) {
				v.a.push_back(parse());
				ws();
				if (*p == ',') {
					p++;
					continue;
				}
				if (*p++ != ']')
					fail("expected ]");
				return v;
			}
		}
		if (c == '"') {
			v.kind = Value::Str;
			p++;
			while (p < e && *p != '"') {
				if (*p == '\\') {
					p++;
					char x = *p++;
					switch (x) {
					case 'n':
						v.s += '\n';
						break;
					case 't':
						v.s += '\t';
						break;
					case 'r':
						v.s += '\r';
						break;
					case 'b':
						v.s += '\b';
						break;
					case 'f':
						v.s += '\f';
						break;
					case 'u': {
						unsigned cp = std::strtoul(std::string(p, p + 4).c_str(), nullptr, 16);
						p += 4;
						if (cp < 0x80)
							v.s += (char)cp;
						else if (cp < 0x800) {
							v.s += (char)(0xC0 | cp >> 6);
							v.s += (char)(0x80 | (cp & 0x3F));
						} else {
							v.s += (char)(0xE0 | cp >> 12);
							v.s += (char)(0x80 | ((cp >> 6) & 0x3F));
							v.s += (char)(0x80 | (cp & 0x3F));
						}
						break;
					}
					default:
						v.s += x;
					}
				} else
					v.s += *p++;
			}
			p++;
			return v;
		}
		if (c == 't' || c == 'f') {
			v.kind = Value::Bool;
			v.b = c == 't';
			p += v.b ? 4 : 5;
			return v;
		}
		if (c == 'n') {
			p += 4;
			return v;
		}
		char* end;
		v.kind = Value::Num;
		v.n = std::strtod(p, &end);
		if (end == p)
			fail("bad value");
		p = end;
		return v;
	}
};

inline Value parse(const std::string& text) {
	Parser ps{ text.data(), text.data() + text.size() };
	return ps.parse();
}

} // namespace gj
