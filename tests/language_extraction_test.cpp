#include <lci/analysis/side_effect_analyzer.h>
#include <lci/parser/parser.h>
#include <lci/parser/unified_extractor.h>

#include <gtest/gtest.h>
#include <tree_sitter/api.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace lci::parser {
namespace {

// Helper: parse source code and return the tree.
UniqueTree parse(Language lang, std::string_view src) {
    UniqueParser parser = make_parser(lang);
    if (!parser) return nullptr;
    TSTree* raw = ts_parser_parse_string(
        parser.get(), nullptr, src.data(),
        static_cast<uint32_t>(src.size()));
    return UniqueTree(raw);
}

// Helper: find symbol by name in results.
const Symbol* find_symbol(const ExtractionResults& r,
                          std::string_view name) {
    for (const auto& s : r.symbols) {
        if (s.name == name) return &s;
    }
    return nullptr;
}

// Helper: count symbols of a given type.
int count_symbols(const ExtractionResults& r, SymbolType type) {
    int n = 0;
    for (const auto& s : r.symbols) {
        if (s.type == type) ++n;
    }
    return n;
}

// Helper: extract and return results for a given language and source.
ExtractionResults extract(Language lang, std::string_view ext,
                          std::string_view src, std::string_view path) {
    auto tree = parse(lang, src);
    if (!tree) return {};

    UnifiedExtractor ue;
    ue.init(src, 1, ext, path);
    ue.extract(tree.get());
    return ue.get_results();
}

// ---------------------------------------------------------------------------
// Go
// ---------------------------------------------------------------------------

constexpr std::string_view kGoSrc = R"(package main

import "fmt"

type Greeter interface {
	Greet(name string) string
}

type MyStruct struct {
	Name string
}

func (m *MyStruct) Greet(name string) string {
	return fmt.Sprintf("Hello, %s!", name)
}

func add(a, b int) int {
	return a + b
}

var globalVar = 42
const Pi = 3.14
)";

TEST(LanguageExtractionTest, Go) {
    auto r = extract(Language::Go, ".go", kGoSrc, "main.go");

    EXPECT_NE(find_symbol(r, "add"), nullptr);
    EXPECT_EQ(find_symbol(r, "add")->type, SymbolType::Function);

    EXPECT_NE(find_symbol(r, "Greet"), nullptr);
    EXPECT_EQ(find_symbol(r, "Greet")->type, SymbolType::Method);

    EXPECT_NE(find_symbol(r, "MyStruct"), nullptr);
    EXPECT_EQ(find_symbol(r, "MyStruct")->type, SymbolType::Struct);

    EXPECT_NE(find_symbol(r, "Greeter"), nullptr);
    EXPECT_EQ(find_symbol(r, "Greeter")->type, SymbolType::Interface);

    EXPECT_NE(find_symbol(r, "globalVar"), nullptr);
    EXPECT_EQ(find_symbol(r, "globalVar")->type, SymbolType::Variable);

    EXPECT_NE(find_symbol(r, "Pi"), nullptr);
    EXPECT_EQ(find_symbol(r, "Pi")->type, SymbolType::Constant);

    ASSERT_FALSE(r.imports.empty());
    bool found_fmt = false;
    for (const auto& imp : r.imports) {
        if (imp.path == "fmt") found_fmt = true;
    }
    EXPECT_TRUE(found_fmt);
}

// Go interface method declarations are symbols: `app.Bootstrap()` on an
// interface-typed value names the SPEC, and without a symbol for it every
// interface-mediated call dropped silently (~20% refs recall, battery audit).
// The interface also contributes a scope so the spec's receiver matches.
TEST(LanguageExtractionTest, GoInterfaceMethodSpecsAreSymbols) {
    constexpr std::string_view src = R"(package main

type App interface {
	Bootstrap() error
	Reload() error
}
)";
    auto r = extract(Language::Go, ".go", src, "app.go");

    int specs = 0;
    for (const auto& sym : r.symbols) {
        if (sym.type != SymbolType::Method) continue;
        if (sym.name == "Bootstrap" || sym.name == "Reload") ++specs;
    }
    EXPECT_EQ(specs, 2) << "interface method specs must extract as methods";

    bool iface_scope = false;
    for (const auto& sc : r.scopes) {
        if (sc.type == ScopeType::Interface && sc.name == "App")
            iface_scope = true;
    }
    EXPECT_TRUE(iface_scope) << "interface must contribute a scope";
}

// ---------------------------------------------------------------------------
// Python
// ---------------------------------------------------------------------------

constexpr std::string_view kPythonSrc = R"(import os
from pathlib import Path

class Animal:
    def __init__(self, name):
        self.name = name

    def speak(self):
        return "..."

class Dog(Animal):
    def speak(self):
        return "Woof!"

def greet(name):
    return f"Hello, {name}"
)";

TEST(LanguageExtractionTest, Python) {
    auto r = extract(Language::Python, ".py", kPythonSrc, "animals.py");

    EXPECT_NE(find_symbol(r, "greet"), nullptr);
    EXPECT_EQ(find_symbol(r, "greet")->type, SymbolType::Function);

    EXPECT_NE(find_symbol(r, "Animal"), nullptr);
    EXPECT_EQ(find_symbol(r, "Animal")->type, SymbolType::Class);

    EXPECT_NE(find_symbol(r, "Dog"), nullptr);
    EXPECT_EQ(find_symbol(r, "Dog")->type, SymbolType::Class);

    EXPECT_GE(count_symbols(r, SymbolType::Method), 3);

    EXPECT_GE(r.imports.size(), 2u);
}

// ---------------------------------------------------------------------------
// Cython (.pyx / .pxd) — Python dialect with cpdef/cdef callables
// ---------------------------------------------------------------------------

constexpr std::string_view kCythonSrc = R"(import numpy as np

cpdef _openmp_effective_n_threads(n_threads=None, only_physical_cores=True):
    return 1

cdef int _compute(int x):
    return x + 1

def _plain_helper(value):
    return value

cdef class Backend:
    cdef int _size

    cpdef reset(self):
        cdef int n = _openmp_effective_n_threads()
        return n
)";

// Discrimination test: fails if .pyx is not mapped to Python
// (language_from_extension) or if the extractor stops recovering cpdef/cdef
// callables that tree-sitter-python degrades to ERROR nodes.
TEST(LanguageExtractionTest, Cython) {
    Language lang{};
    ASSERT_TRUE(language_from_extension(".pyx", lang));
    EXPECT_EQ(lang, Language::Python);
    ASSERT_TRUE(language_from_extension(".pxd", lang));
    EXPECT_EQ(lang, Language::Python);

    auto r = extract(Language::Python, ".pyx", kCythonSrc, "_helpers.pyx");

    // cpdef function is recovered at its true line, exactly once (the call
    // site inside reset() must not be mistaken for a second definition).
    const Symbol* cpdef_fn = find_symbol(r, "_openmp_effective_n_threads");
    ASSERT_NE(cpdef_fn, nullptr);
    EXPECT_EQ(cpdef_fn->type, SymbolType::Function);
    EXPECT_EQ(cpdef_fn->line, 3);
    int cpdef_count = 0;
    for (const auto& s : r.symbols)
        if (s.name == "_openmp_effective_n_threads") ++cpdef_count;
    EXPECT_EQ(cpdef_count, 1);

    // cdef (typed) function and cpdef method are recovered.
    EXPECT_NE(find_symbol(r, "_compute"), nullptr);
    EXPECT_NE(find_symbol(r, "reset"), nullptr);

    // Plain def and cdef class parse through the grammar as usual.
    EXPECT_NE(find_symbol(r, "_plain_helper"), nullptr);
    ASSERT_NE(find_symbol(r, "Backend"), nullptr);
    EXPECT_EQ(find_symbol(r, "Backend")->type, SymbolType::Class);
}

// ---------------------------------------------------------------------------
// JavaScript
// ---------------------------------------------------------------------------

constexpr std::string_view kJsSrc = R"(import { foo } from './utils';

function greet(name) {
    return `Hello, ${name}`;
}

class Animal {
    constructor(name) {
        this.name = name;
    }

    speak() {
        return "...";
    }
}

const add = (a, b) => a + b;

let count = 0;
)";

TEST(LanguageExtractionTest, JavaScript) {
    auto r = extract(Language::JavaScript, ".js", kJsSrc, "app.js");

    EXPECT_NE(find_symbol(r, "greet"), nullptr);
    EXPECT_EQ(find_symbol(r, "greet")->type, SymbolType::Function);

    EXPECT_NE(find_symbol(r, "Animal"), nullptr);
    EXPECT_EQ(find_symbol(r, "Animal")->type, SymbolType::Class);

    EXPECT_GE(count_symbols(r, SymbolType::Method), 1);

    // Arrow function assigned to const creates dual symbols
    EXPECT_NE(find_symbol(r, "add"), nullptr);

    ASSERT_FALSE(r.imports.empty());
}

// ---------------------------------------------------------------------------
// TypeScript
// ---------------------------------------------------------------------------

constexpr std::string_view kTsSrc = R"(import { Logger } from './logger';

interface Printable {
    toString(): string;
}

type ID = string | number;

enum Color {
    Red,
    Green,
    Blue,
}

class Shape implements Printable {
    constructor(public name: string) {}

    toString(): string {
        return this.name;
    }
}

function area(width: number, height: number): number {
    return width * height;
}
)";

TEST(LanguageExtractionTest, TypeScript) {
    auto r = extract(Language::TypeScript, ".ts", kTsSrc, "shapes.ts");

    EXPECT_NE(find_symbol(r, "area"), nullptr);
    EXPECT_EQ(find_symbol(r, "area")->type, SymbolType::Function);

    EXPECT_NE(find_symbol(r, "Shape"), nullptr);
    EXPECT_EQ(find_symbol(r, "Shape")->type, SymbolType::Class);

    EXPECT_NE(find_symbol(r, "Printable"), nullptr);
    EXPECT_EQ(find_symbol(r, "Printable")->type, SymbolType::Interface);

    EXPECT_NE(find_symbol(r, "ID"), nullptr);
    EXPECT_EQ(find_symbol(r, "ID")->type, SymbolType::Type);

    EXPECT_NE(find_symbol(r, "Color"), nullptr);
    EXPECT_EQ(find_symbol(r, "Color")->type, SymbolType::Enum);

    ASSERT_FALSE(r.imports.empty());
}

// ---------------------------------------------------------------------------
// Rust
// ---------------------------------------------------------------------------

constexpr std::string_view kRustSimple = R"RUST(
fn standalone() -> i32 {
    42
}

struct Point {
    x: f64,
    y: f64,
}

impl Point {
    fn method(&self) -> f64 {
        self.x
    }
}

fn after_impl() -> i32 {
    0
}
)RUST";

constexpr std::string_view kRustSrc = R"RUST(use std::collections::HashMap;

mod utils;

struct Point {
    x: f64,
    y: f64,
}

enum Shape {
    Circle(f64),
    Rectangle(f64, f64),
}

trait Drawable {
    fn draw(&self);
}

impl Drawable for Point {
    fn draw(&self) {}
}

fn distance(a: &Point, b: &Point) -> f64 {
    0.0
}
)RUST";

TEST(LanguageExtractionTest, RustFunctionVsMethod) {
    auto r = extract(Language::Rust, ".rs", kRustSimple, "simple.rs");

    const Symbol* standalone = find_symbol(r, "standalone");
    ASSERT_NE(standalone, nullptr);
    EXPECT_EQ(standalone->type, SymbolType::Function);

    const Symbol* method = find_symbol(r, "method");
    ASSERT_NE(method, nullptr);
    EXPECT_EQ(method->type, SymbolType::Method);

    // after_impl should be Function (context restored after impl block)
    const Symbol* after = find_symbol(r, "after_impl");
    ASSERT_NE(after, nullptr);
    EXPECT_EQ(after->type, SymbolType::Function);
}

TEST(LanguageExtractionTest, Rust) {
    auto r = extract(Language::Rust, ".rs", kRustSrc, "shapes.rs");

    EXPECT_NE(find_symbol(r, "distance"), nullptr);
    EXPECT_EQ(find_symbol(r, "distance")->type, SymbolType::Function);

    EXPECT_NE(find_symbol(r, "Point"), nullptr);
    EXPECT_EQ(find_symbol(r, "Point")->type, SymbolType::Struct);

    EXPECT_NE(find_symbol(r, "Shape"), nullptr);
    EXPECT_EQ(find_symbol(r, "Shape")->type, SymbolType::Enum);

    EXPECT_NE(find_symbol(r, "Drawable"), nullptr);
    EXPECT_EQ(find_symbol(r, "Drawable")->type, SymbolType::Trait);

    // impl block
    EXPECT_GE(count_symbols(r, SymbolType::Impl), 1);

    // draw as method inside impl
    EXPECT_NE(find_symbol(r, "draw"), nullptr);
    EXPECT_EQ(find_symbol(r, "draw")->type, SymbolType::Method);

    // Module
    EXPECT_NE(find_symbol(r, "utils"), nullptr);
    EXPECT_EQ(find_symbol(r, "utils")->type, SymbolType::Module);

    // Imports
    ASSERT_FALSE(r.imports.empty());
}

// ---------------------------------------------------------------------------
// C++
// ---------------------------------------------------------------------------

constexpr std::string_view kCppSrc = R"(#include <vector>
#include <string>

namespace shapes {

struct Point {
    double x;
    double y;
};

enum class Color {
    Red,
    Green,
    Blue,
};

class Shape {
public:
    virtual void draw() = 0;
};

double distance(const Point& a, const Point& b) {
    return 0.0;
}

}  // namespace shapes
)";

TEST(LanguageExtractionTest, Cpp) {
    auto r = extract(Language::Cpp, ".cpp", kCppSrc, "shapes.cpp");

    EXPECT_NE(find_symbol(r, "distance"), nullptr);
    EXPECT_EQ(find_symbol(r, "distance")->type, SymbolType::Function);

    EXPECT_NE(find_symbol(r, "Point"), nullptr);
    EXPECT_EQ(find_symbol(r, "Point")->type, SymbolType::Struct);

    EXPECT_NE(find_symbol(r, "Color"), nullptr);
    EXPECT_EQ(find_symbol(r, "Color")->type, SymbolType::Enum);

    EXPECT_NE(find_symbol(r, "Shape"), nullptr);
    EXPECT_EQ(find_symbol(r, "Shape")->type, SymbolType::Class);

    EXPECT_NE(find_symbol(r, "shapes"), nullptr);
    EXPECT_EQ(find_symbol(r, "shapes")->type, SymbolType::Namespace);

    // Imports
    EXPECT_GE(r.imports.size(), 2u);
}

// A `}  // namespace foo` closing-brace comment is a TRAILING comment on the
// namespace, not a leading doc comment for whatever follows it. Before the
// fix, extract_doc_comment took the immediately preceding sibling
// unconditionally and attributed that trailing comment to the next
// function's doc_comment.
constexpr std::string_view kCppTrailingNamespaceCommentSrc = R"(
namespace ns {
int helper() { return 0; }
}  // namespace ns

int build_report() {
    return helper();
}
)";

TEST(LanguageExtractionTest, CppTrailingNamespaceCommentIsNotADocComment) {
    auto r = extract(Language::Cpp, ".cpp", kCppTrailingNamespaceCommentSrc,
                     "report.cpp");

    auto* sym = find_symbol(r, "build_report");
    ASSERT_NE(sym, nullptr);

    // Doc comments live in ExtractionResults::declarations, keyed by the
    // declaration node's 0-based (row, column) -- Symbol::line/column are
    // the same position 1-based.
    PositionKey key{sym->line - 1, sym->column - 1};
    auto it = r.declarations.find(key);
    ASSERT_NE(it, r.declarations.end())
        << "build_report should still have a declaration-metadata entry "
           "(for its signature), just no doc comment";
    EXPECT_TRUE(it->second.doc_comment.empty());
}

TEST(LanguageExtractionTest, CppReferences) {
    constexpr std::string_view kCppRefsSrc = R"(class SlabAllocator {};

inline void put_to_tier() {}

inline void use_ref() {
    put_to_tier();
    SlabAllocator allocator;
}
)";

    auto r = extract(Language::Cpp, ".hpp", kCppRefsSrc, "alloc.hpp");

    bool saw_call = false;
    bool saw_type_usage = false;
    for (const auto& ref : r.references) {
        if (ref.type == ReferenceType::Call &&
            ref.referenced_name == "put_to_tier") {
            saw_call = true;
        }
        if (ref.type == ReferenceType::Usage &&
            ref.referenced_name == "SlabAllocator") {
            saw_type_usage = true;
        }
    }

    EXPECT_TRUE(saw_call);
    EXPECT_TRUE(saw_type_usage);
}

// ---------------------------------------------------------------------------
// C
// ---------------------------------------------------------------------------

constexpr std::string_view kCSrc = R"(#include <stdio.h>
#include <stdlib.h>

struct Point {
    double x;
    double y;
};

enum Color {
    RED,
    GREEN,
    BLUE,
};

void print_point(struct Point p) {
    printf("(%f, %f)\n", p.x, p.y);
}

double distance(struct Point a, struct Point b) {
    return 0.0;
}
)";

TEST(LanguageExtractionTest, C) {
    auto r = extract(Language::C, ".c", kCSrc, "shapes.c");

    EXPECT_NE(find_symbol(r, "distance"), nullptr);
    EXPECT_EQ(find_symbol(r, "distance")->type, SymbolType::Function);

    EXPECT_NE(find_symbol(r, "print_point"), nullptr);
    EXPECT_EQ(find_symbol(r, "print_point")->type, SymbolType::Function);

    EXPECT_NE(find_symbol(r, "Point"), nullptr);
    EXPECT_EQ(find_symbol(r, "Point")->type, SymbolType::Struct);

    EXPECT_NE(find_symbol(r, "Color"), nullptr);
    EXPECT_EQ(find_symbol(r, "Color")->type, SymbolType::Enum);

    EXPECT_GE(r.imports.size(), 2u);
}

// ---------------------------------------------------------------------------
// Java
// ---------------------------------------------------------------------------

constexpr std::string_view kJavaSrc = R"(package com.example;

import java.util.List;

public class Animal {
    private String name;

    public Animal(String name) {
        this.name = name;
    }

    public String getName() {
        return name;
    }
}

interface Drawable {
    void draw();
}

enum Color {
    RED,
    GREEN,
    BLUE,
}
)";

TEST(LanguageExtractionTest, Java) {
    auto r = extract(Language::Java, ".java", kJavaSrc, "Animal.java");

    EXPECT_NE(find_symbol(r, "Animal"), nullptr);
    EXPECT_EQ(find_symbol(r, "Animal")->type, SymbolType::Class);

    EXPECT_NE(find_symbol(r, "getName"), nullptr);
    EXPECT_EQ(find_symbol(r, "getName")->type, SymbolType::Method);

    EXPECT_NE(find_symbol(r, "Drawable"), nullptr);
    EXPECT_EQ(find_symbol(r, "Drawable")->type, SymbolType::Interface);

    EXPECT_NE(find_symbol(r, "Color"), nullptr);
    EXPECT_EQ(find_symbol(r, "Color")->type, SymbolType::Enum);

    // Constructor
    EXPECT_GE(count_symbols(r, SymbolType::Constructor), 1);

    // Imports (package + import declaration)
    EXPECT_GE(r.imports.size(), 2u);
}

// ---------------------------------------------------------------------------
// C#
// ---------------------------------------------------------------------------

constexpr std::string_view kCSharpSrc = R"(using System;
using System.Collections.Generic;

namespace MyApp
{
    public class Animal
    {
        public string Name { get; set; }

        public Animal(string name)
        {
            Name = name;
        }

        public string Speak()
        {
            return "...";
        }
    }

    public interface IDrawable
    {
        void Draw();
    }

    public struct Point
    {
        public double X;
        public double Y;
    }

    public enum Color
    {
        Red,
        Green,
        Blue,
    }
}
)";

TEST(LanguageExtractionTest, CSharp) {
    auto r = extract(Language::CSharp, ".cs", kCSharpSrc, "Animal.cs");

    EXPECT_NE(find_symbol(r, "Animal"), nullptr);
    EXPECT_EQ(find_symbol(r, "Animal")->type, SymbolType::Class);

    EXPECT_NE(find_symbol(r, "Speak"), nullptr);
    EXPECT_EQ(find_symbol(r, "Speak")->type, SymbolType::Method);

    EXPECT_NE(find_symbol(r, "IDrawable"), nullptr);
    EXPECT_EQ(find_symbol(r, "IDrawable")->type, SymbolType::Interface);

    EXPECT_NE(find_symbol(r, "Point"), nullptr);
    EXPECT_EQ(find_symbol(r, "Point")->type, SymbolType::Struct);

    EXPECT_NE(find_symbol(r, "Color"), nullptr);
    EXPECT_EQ(find_symbol(r, "Color")->type, SymbolType::Enum);

    // Namespace
    EXPECT_NE(find_symbol(r, "MyApp"), nullptr);
    EXPECT_EQ(find_symbol(r, "MyApp")->type, SymbolType::Namespace);

    // Constructor
    EXPECT_GE(count_symbols(r, SymbolType::Constructor), 1);

    // Using directives as imports
    EXPECT_GE(r.imports.size(), 2u);
}

// ---------------------------------------------------------------------------
// PHP
// ---------------------------------------------------------------------------

constexpr std::string_view kPhpSrc = R"(<?php

namespace App\Models;

use App\Contracts\HasName;

class Animal {
    private string $name;

    public function __construct(string $name) {
        $this->name = $name;
    }

    public function getName(): string {
        return $this->name;
    }
}

interface Drawable {
    public function draw(): void;
}

trait HasAge {
    public function getAge(): int {
        return $this->age;
    }
}

enum Color {
    case Red;
    case Green;
    case Blue;
}

function greet(string $name): string {
    return "Hello, {$name}";
}
)";

TEST(LanguageExtractionTest, PHP) {
    auto r = extract(Language::PHP, ".php", kPhpSrc, "Animal.php");

    EXPECT_NE(find_symbol(r, "Animal"), nullptr);
    EXPECT_EQ(find_symbol(r, "Animal")->type, SymbolType::Class);

    EXPECT_NE(find_symbol(r, "greet"), nullptr);
    EXPECT_EQ(find_symbol(r, "greet")->type, SymbolType::Function);

    EXPECT_NE(find_symbol(r, "Drawable"), nullptr);
    EXPECT_EQ(find_symbol(r, "Drawable")->type, SymbolType::Interface);

    EXPECT_NE(find_symbol(r, "HasAge"), nullptr);
    EXPECT_EQ(find_symbol(r, "HasAge")->type, SymbolType::Trait);

    EXPECT_NE(find_symbol(r, "Color"), nullptr);
    EXPECT_EQ(find_symbol(r, "Color")->type, SymbolType::Enum);

    // Methods inside class
    EXPECT_GE(count_symbols(r, SymbolType::Method), 2);

    // Namespace
    auto* ns = find_symbol(r, "App\\Models");
    EXPECT_NE(ns, nullptr);
}

// ---------------------------------------------------------------------------
// Kotlin
// ---------------------------------------------------------------------------

constexpr std::string_view kKotlinSrc = R"(package com.example

import kotlin.math.sqrt

class Point(val x: Double, val y: Double)

interface Drawable {
    fun draw()
}

object Singleton {
    val instance = "singleton"
}

enum class Color {
    RED,
    GREEN,
    BLUE,
}

fun distance(a: Point, b: Point): Double {
    return sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y))
}
)";

TEST(LanguageExtractionTest, Kotlin) {
    auto tree = parse(Language::Kotlin, kKotlinSrc);
    ASSERT_NE(tree, nullptr);

    auto r = extract(Language::Kotlin, ".kt", kKotlinSrc, "Shapes.kt");

    const Symbol* point = find_symbol(r, "Point");
    ASSERT_NE(point, nullptr);
    EXPECT_EQ(point->type, SymbolType::Class);
}

// ---------------------------------------------------------------------------
// Zig
// ---------------------------------------------------------------------------

constexpr std::string_view kZigSrc = R"(const std = @import("std");

const Point = struct {
    x: f64,
    y: f64,
};

const Color = union(enum) {
    red,
    green,
    blue,
};

fn distance(a: Point, b: Point) f64 {
    const dx = a.x - b.x;
    const dy = a.y - b.y;
    return @sqrt(dx * dx + dy * dy);
}

pub fn main() !void {
    const stdout = std.io.getStdOut().writer();
    try stdout.print("Hello\n", .{});
}
)";

TEST(LanguageExtractionTest, Zig) {
    auto r = extract(Language::Zig, ".zig", kZigSrc, "main.zig");

    auto tree = parse(Language::Zig, kZigSrc);
    if (!tree) {
        GTEST_SKIP() << "Zig parser unavailable";
    }

    EXPECT_NE(find_symbol(r, "distance"), nullptr);
    EXPECT_EQ(find_symbol(r, "distance")->type, SymbolType::Function);

    EXPECT_NE(find_symbol(r, "main"), nullptr);
    EXPECT_EQ(find_symbol(r, "main")->type, SymbolType::Function);

    // Zig structs via variable_declaration
    EXPECT_NE(find_symbol(r, "Point"), nullptr);
    EXPECT_EQ(find_symbol(r, "Point")->type, SymbolType::Struct);

    EXPECT_NE(find_symbol(r, "Color"), nullptr);
    EXPECT_EQ(find_symbol(r, "Color")->type, SymbolType::Struct);
}

// Zig decl-literal calls (`var b: std.ArrayList(u8) = try .initCapacity(a, n)`)
// have NO receiver expression — the type is inferred from the annotation, which
// is usually external. An empty receiver read as "self" made these bare-name
// calls, and the unique-candidate fallback linked all of them to whatever
// project symbol shared the name (zls's own Stack.initCapacity collected 28
// std-container call sites, 2026-08-30 audit). No local type evidence means
// foreign receiver: resolve only through real evidence.
TEST(LanguageExtractionTest, ZigDeclLiteralCallIsForeignReceiver) {
    constexpr std::string_view src = R"(const std = @import("std");

pub fn build(allocator: std.mem.Allocator) !void {
    var buf: std.ArrayList(u8) = try .initCapacity(allocator, 16);
    _ = buf;
}
)";
    auto tree = parse(Language::Zig, src);
    if (!tree) {
        GTEST_SKIP() << "Zig parser unavailable";
    }
    auto r = extract(Language::Zig, ".zig", src, "m.zig");

    bool found = false;
    for (const auto& ref : r.references) {
        if (ref.referenced_name == "initCapacity" &&
            ref.type == ReferenceType::Call) {
            found = true;
            EXPECT_TRUE(ref.foreign_receiver)
                << "decl-literal call with no receiver must be foreign";
        }
    }
    EXPECT_TRUE(found) << "decl-literal call ref not extracted at all";
}

// Call references carry the call site's argument count so resolution can
// tell overload delegation (create(x) inside create(x, y)) from recursion —
// the okhttp audit found 6/8 recursion entries were arity-collapsed overloads.
TEST(LanguageExtractionTest, KotlinCallRefCarriesArgCount) {
    constexpr std::string_view src = R"(class Part {
    fun create(a: Int, b: Int): Int {
        return create(a)
    }
    fun create(a: Int): Int = a
}
)";
    auto tree = parse(Language::Kotlin, src);
    if (!tree) {
        GTEST_SKIP() << "Kotlin parser unavailable";
    }
    auto r = extract(Language::Kotlin, ".kt", src, "part.kt");

    bool found = false;
    for (const auto& ref : r.references) {
        if (ref.type != ReferenceType::Call) continue;
        if (ref.referenced_name.find("create") == std::string::npos) continue;
        found = true;
        EXPECT_EQ(static_cast<int>(ref.call_arg_count), 1)
            << "call site passes one argument";
    }
    EXPECT_TRUE(found) << "no call ref extracted for create";
}

// `const m = @import("x.zig")` makes m an alias of file x; a call m.func()
// must emit qualified with the imported file's stem so resolution has import
// evidence instead of dropping the edge as an unknown foreign receiver.
TEST(LanguageExtractionTest, ZigImportAliasCallQualifiesWithFileStem) {
    constexpr std::string_view src = R"(const analysis = @import("analysis.zig");
const std = @import("std");

pub fn run() void {
    analysis.resolveType();
    std.debug.print("x", .{});
}
)";
    auto tree = parse(Language::Zig, src);
    if (!tree) {
        GTEST_SKIP() << "Zig parser unavailable";
    }
    auto r = extract(Language::Zig, ".zig", src, "main.zig");

    bool found = false;
    for (const auto& ref : r.references) {
        if (ref.type != ReferenceType::Call) continue;
        if (ref.referenced_name == "analysis.resolveType") found = true;
    }
    EXPECT_TRUE(found)
        << "alias call must qualify as analysis.resolveType";
}

// Kotlin class properties (declared in the body or the primary constructor)
// keep their types across the class's methods: local_var_types_ is cleared on
// every function_declaration, so property-receiver calls degraded to unknown
// foreign receivers and dropped — the okhttp audit's "183 single-file
// communities" under-connection.
TEST(LanguageExtractionTest, KotlinPropertyReceiverQualifies) {
    constexpr std::string_view src = R"(class Pump(private val engine: Engine) {
    val backup: Engine = Engine()

    fun start(): Int {
        return engine.ignite() + backup.ignite()
    }
}
class Engine {
    fun ignite(): Int = 1
}
)";
    auto tree = parse(Language::Kotlin, src);
    if (!tree) {
        GTEST_SKIP() << "Kotlin parser unavailable";
    }
    auto r = extract(Language::Kotlin, ".kt", src, "pump.kt");

    int qualified = 0;
    for (const auto& ref : r.references) {
        if (ref.type != ReferenceType::Call) continue;
        if (ref.referenced_name == "Engine.ignite") ++qualified;
    }
    EXPECT_EQ(qualified, 2)
        << "both ctor-property and body-property receivers must qualify";
}

// Function-value references: a function passed as a value (callback/handler
// registration) must produce a reference so the target shows callers and is
// not judged dead. The 2026-08-31 audits found this was the top cross-language
// gap (Go handlers registered by value scored 8/8 false-positive dead).
// C++ nested-type disambiguation: a qualified type use `Outer::Inner` must
// carry the scope so it resolves to the Inner nested in Outer, not a same-named
// type elsewhere. Dropping the qualifier made ReferenceTracker::Snapshot (the
// heavily-used one) show 0 refs while a minor same-named Snapshot got them.
TEST(LanguageExtractionTest, CppQualifiedTypeRefKeepsScope) {
    constexpr std::string_view src = R"(struct Outer {
    struct Inner { int x; };
};
struct Inner { int y; };
Outer::Inner make();
)";
    auto r = extract(Language::Cpp, ".cpp", src, "m.cpp");
    bool has_qualified = false;
    for (const auto& ref : r.references) {
        if (ref.referenced_name == "Outer.Inner") has_qualified = true;
    }
    EXPECT_TRUE(has_qualified)
        << "Outer::Inner must emit a scope-qualified type reference";
}

// Go inferred-type locals: `x := NewApp()` types x by NewApp's return type,
// so x.Method() resolves. The extractor records the function return type
// (owner "$ret") and emits the call as "$ret.NewApp.Method" for the resolver's
// field-access chain to decode.
TEST(LanguageExtractionTest, GoInferredTypeLocalFromConstructor) {
    constexpr std::string_view src = R"(package main

func NewApp() *App { return nil }
type App struct{}
func use() {
    x := NewApp()
    x.Run()
}
)";
    auto r = extract(Language::Go, ".go", src, "m.go");
    bool ret_captured = false;
    for (const auto& ft : r.field_types) {
        if (ft.owner == "$ret" && ft.field == "NewApp" && ft.type == "App")
            ret_captured = true;
    }
    EXPECT_TRUE(ret_captured) << "NewApp's return type must be recorded";
    bool chained_call = false;
    for (const auto& ref : r.references) {
        if (ref.referenced_name == "$ret.NewApp.Run") chained_call = true;
    }
    EXPECT_TRUE(chained_call)
        << "x.Run() where x := NewApp() must emit the return-type chain";
}

// PHP traits are compile-time copy-paste: `use Helper;` inside a class gives
// the class the trait's methods, so it emits an Extends reference the resolver
// can follow ($this->traitMethod() resolves through the class to the trait).
TEST(LanguageExtractionTest, PhpTraitUseEmitsExtends) {
    constexpr std::string_view src = R"(<?php
trait Helper {
    public function help() { return 1; }
}
class Service {
    use Helper;
    public function run() { return $this->help(); }
}
)";
    auto tree = parse(Language::PHP, src);
    if (!tree) GTEST_SKIP() << "PHP parser unavailable";
    auto r = extract(Language::PHP, ".php", src, "svc.php");
    bool has_extends_helper = false;
    for (const auto& ref : r.references) {
        if (ref.type == ReferenceType::Extends &&
            ref.referenced_name == "Helper")
            has_extends_helper = true;
    }
    EXPECT_TRUE(has_extends_helper)
        << "use Helper must emit an Extends reference to the trait";
}

TEST(LanguageExtractionTest, GoFunctionValueReference) {
    constexpr std::string_view src = R"(package main

func caller() { route(target); register(target) }
func route(h func()) { h() }
func register(h func()) {}
func target() {}
)";
    auto r = extract(Language::Go, ".go", src, "m.go");
    int refs_to_target = 0;
    for (const auto& ref : r.references) {
        if (ref.referenced_name == "target") ++refs_to_target;
    }
    EXPECT_GE(refs_to_target, 2)
        << "target passed as a value twice must be referenced";
}

TEST(LanguageExtractionTest, PhpFunctionValueReference) {
    constexpr std::string_view src = R"(<?php
function caller() {
    array_map('handler', $items);
    register(handler(...));
}
function handler($x) { return $x; }
)";
    auto tree = parse(Language::PHP, src);
    if (!tree) GTEST_SKIP() << "PHP parser unavailable";
    auto r = extract(Language::PHP, ".php", src, "m.php");
    int refs = 0;
    for (const auto& ref : r.references)
        if (ref.referenced_name == "handler") ++refs;
    EXPECT_GE(refs, 1)
        << "string callable / first-class callable must reference handler";
}

TEST(LanguageExtractionTest, CppFunctionValueReference) {
    constexpr std::string_view src = R"(void handler();
void reg(void (*f)());
void caller() {
    reg(handler);
    auto f = handler;
}
void handler() {}
)";
    auto r = extract(Language::Cpp, ".cpp", src, "m.cpp");
    int refs = 0;
    for (const auto& ref : r.references)
        if (ref.referenced_name == "handler") ++refs;
    EXPECT_GE(refs, 2)
        << "&handler / bare handler passed as a value must reference it";
}

// ---------------------------------------------------------------------------
// Ruby
// ---------------------------------------------------------------------------

constexpr std::string_view kRubySrc = R"(require 'json'

module Animals
  class Dog
    def initialize(name)
      @name = name
    end

    def speak
      "Woof!"
    end
  end

  class Cat
    def speak
      "Meow!"
    end
  end
end

def greet(name)
  "Hello, #{name}"
end
)";

TEST(LanguageExtractionTest, Ruby) {
    auto tree = parse(Language::Ruby, kRubySrc);
    ASSERT_NE(tree, nullptr);

    auto r = extract(Language::Ruby, ".rb", kRubySrc, "animals.rb");

    const Symbol* dog = find_symbol(r, "Dog");
    ASSERT_NE(dog, nullptr);
    EXPECT_EQ(dog->type, SymbolType::Class);

    const Symbol* cat = find_symbol(r, "Cat");
    ASSERT_NE(cat, nullptr);
    EXPECT_EQ(cat->type, SymbolType::Class);

    // Ruby methods
    EXPECT_GE(count_symbols(r, SymbolType::Method), 2);
}

// Ruby cyclomatic complexity. The 2026-08-30 multi-repo validation sweep found
// every Ruby function reporting cc=1: the counter only knew C-family/Go/JS
// node types (if_statement, binary_expression) while tree-sitter-ruby emits
// bare `if`, `elsif`, `when`, `binary`, modifier forms, etc. These snippets pin
// each Ruby branch-point class the counter must price.
TEST(LanguageExtractionTest, RubyComplexity) {
    constexpr std::string_view src = R"(def classify(x)
  if x > 10
    "big"
  elsif x > 5
    "medium"
  else
    "small"
  end
end

def scan(items)
  count = 0
  items.each do |i|
    count += 1 if i.odd?
  end
  while count > 0
    count -= 1
  end
  until count > 3
    count += 1
  end
  count
end

def dispatch(kind)
  case kind
  when :a
    1
  when :b
    2
  else
    3
  end
rescue StandardError
  0
end

def gates(a, b)
  return 1 if a && b
  return 2 if a || b
  a ? 3 : 4
end

def plain
  42
end
)";
    auto tree = parse(Language::Ruby, src);
    if (!tree) {
        GTEST_SKIP() << "Ruby parser unavailable";
    }
    auto r = extract(Language::Ruby, ".rb", src, "cc.rb");

    auto cc_of = [&](std::string_view name) {
        const Symbol* s = find_symbol(r, name);
        EXPECT_NE(s, nullptr) << name;
        if (s == nullptr) return -1;
        for (const auto& [key, cx] : r.complexity) {
            if (key.line == s->line && key.column == s->column) return cx;
        }
        return -1;
    };

    // Exact values: a lower bound let the keyword-token double count
    // (`if` statement + its anonymous `if` token) pass unnoticed.
    // base 1 + if + elsif
    EXPECT_EQ(cc_of("classify"), 3);
    // base 1 + modifier-if + while + until
    EXPECT_EQ(cc_of("scan"), 4);
    // base 1 + 2x when + rescue
    EXPECT_EQ(cc_of("dispatch"), 4);
    // base 1 + 2x modifier-if + && + || + ternary
    EXPECT_EQ(cc_of("gates"), 6);
    // no branch points at all
    EXPECT_EQ(cc_of("plain"), 1);
}

// One `if` is one decision point in every language: complexity 2. The
// counter matched node types by name, and every grammar also emits an
// anonymous keyword token typed `if`, so each `if` statement counted twice
// (complexity 3). One loop likewise scores 2.
TEST(LanguageExtractionTest, OneBranchScoresTwoInEveryLanguage) {
    struct Case {
        Language lang;
        std::string_view ext;
        std::string_view src;
    };
    const Case cases[] = {
        {Language::Go, ".go",
         "package m\nfunc Branch(x int) int {\n\tif x > 0 {\n\t\treturn 1\n\t}\n\treturn 0\n}\n"
         "func Loop(x int) {\n\tfor x > 0 {\n\t\tx--\n\t}\n}\n"},
        {Language::Python, ".py",
         "def Branch(x):\n    if x > 0:\n        return 1\n    return 0\n\n"
         "def Loop(x):\n    while x > 0:\n        x -= 1\n"},
        {Language::JavaScript, ".js",
         "function Branch(x) {\n  if (x > 0) { return 1; }\n  return 0;\n}\n"
         "function Loop(x) {\n  while (x > 0) { x--; }\n}\n"},
        {Language::TypeScript, ".ts",
         "function Branch(x: number): number {\n  if (x > 0) { return 1; }\n  return 0;\n}\n"
         "function Loop(x: number): void {\n  for (;x > 0;) { x--; }\n}\n"},
        {Language::Java, ".java",
         "class K {\n  int Branch(int x) {\n    if (x > 0) { return 1; }\n    return 0;\n  }\n"
         "  void Loop(int x) {\n    while (x > 0) { x--; }\n  }\n}\n"},
        {Language::CSharp, ".cs",
         "class K {\n  int Branch(int x) {\n    if (x > 0) { return 1; }\n    return 0;\n  }\n"
         "  void Loop(int x) {\n    while (x > 0) { x--; }\n  }\n}\n"},
        {Language::C, ".c",
         "int Branch(int x) {\n  if (x > 0) { return 1; }\n  return 0;\n}\n"
         "void Loop(int x) {\n  while (x > 0) { x--; }\n}\n"},
        {Language::Cpp, ".cpp",
         "int Branch(int x) {\n  if (x > 0) { return 1; }\n  return 0;\n}\n"
         "void Loop(int x) {\n  for (; x > 0; --x) {}\n}\n"},
        {Language::Rust, ".rs",
         "fn Branch(x: i32) -> i32 {\n    if x > 0 { return 1; }\n    0\n}\n"
         "fn Loop(mut x: i32) {\n    while x > 0 { x -= 1; }\n}\n"},
        {Language::Kotlin, ".kt",
         "fun Branch(x: Int): Int {\n    if (x > 0) { return 1 }\n    return 0\n}\n"
         "fun Loop(y: Int) {\n    var x = y\n    while (x > 0) { x -= 1 }\n}\n"},
        {Language::PHP, ".php",
         "<?php\nfunction Branch($x) {\n  if ($x > 0) { return 1; }\n  return 0;\n}\n"
         "function Loop($x) {\n  while ($x > 0) { $x--; }\n}\n"},
        {Language::Zig, ".zig",
         "fn Branch(x: i32) i32 {\n    if (x > 0) {\n        return 1;\n    }\n    return 0;\n}\n"
         "fn Loop(y: i32) void {\n    var x = y;\n    while (x > 0) {\n        x -= 1;\n    }\n}\n"},
        {Language::Ruby, ".rb",
         "def Branch(x)\n  if x > 0\n    return 1\n  end\n  0\nend\n\n"
         "def Loop(x)\n  while x > 0\n    x -= 1\n  end\nend\n"},
    };
    for (const auto& c : cases) {
        if (!parse(c.lang, c.src)) {
            ADD_FAILURE() << c.ext << " parser unavailable";
            continue;
        }
        auto r = extract(c.lang, c.ext, c.src, std::string("cc") + std::string(c.ext));
        for (std::string_view name : {"Branch", "Loop"}) {
            const Symbol* s = find_symbol(r, name);
            ASSERT_NE(s, nullptr) << c.ext << " " << name;
            int cc = -1;
            for (const auto& [key, cx] : r.complexity) {
                if (key.line == s->line && key.column == s->column) cc = cx;
            }
            EXPECT_EQ(cc, 2) << c.ext << " " << name;
        }
    }
}

// PAR-11: the complexity visitor's construct list omitted several grammars'
// multi-way and boolean spellings, so their decision points scored 0. Each
// fixture below isolates ONE construct; the function baseline is 1, so the
// expected total is 1 + the construct's contribution. A minimal no-branch
// function in the same grammar (criterion 2) pins the baseline.
TEST(LanguageExtractionTest, ComplexityCountsMultiWayConstructs) {
    struct Case {
        Language lang;
        std::string_view ext;
        std::string_view src;
        std::string_view fn;
        int contribution;
    };
    const Case cases[] = {
        // Python if/elif/elif: `if_statement` + two `elif_clause` = 3.
        {Language::Python, ".py",
         "def f(a, b, c):\n"
         "    if a:\n        return 1\n"
         "    elif b:\n        return 2\n"
         "    elif c:\n        return 3\n"
         "    return 0\n",
         "f", 3},
        // Rust 3-arm match: three `match_arm`.
        {Language::Rust, ".rs",
         "fn f(x: i32) -> i32 {\n"
         "    match x {\n"
         "        1 => 1,\n"
         "        2 => 2,\n"
         "        _ => 0,\n"
         "    }\n"
         "}\n",
         "f", 3},
        // Java 3-case switch: three `switch_label` (`case`), no default.
        {Language::Java, ".java",
         "class K { int f(int x) { switch (x) {"
         " case 1: return 1; case 2: return 2; case 3: return 3; }"
         " return 0; } }\n",
         "f", 3},
        // Kotlin 3-entry when: three `when_entry`, no `else`.
        {Language::Kotlin, ".kt",
         "fun f(x: Int): Int { return when (x) {"
         " 1 -> 1; 2 -> 2; 3 -> 3 } }\n",
         "f", 3},
        // Python `a and b or c`: two `boolean_operator` nodes.
        {Language::Python, ".py",
         "def f(a, b, c):\n    return a and b or c\n",
         "f", 2},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.ext);
        if (!parse(c.lang, c.src)) {
            ADD_FAILURE() << c.ext << " parser unavailable";
            continue;
        }
        auto r = extract(c.lang, c.ext, c.src,
                         std::string("cx") + std::string(c.ext));
        const Symbol* s = find_symbol(r, c.fn);
        ASSERT_NE(s, nullptr) << c.ext << " " << c.fn;
        int cc = -1;
        for (const auto& [key, cx] : r.complexity) {
            if (key.line == s->line && key.column == s->column) cc = cx;
        }
        EXPECT_EQ(cc, 1 + c.contribution)
            << c.ext << " " << c.fn << " total complexity";
    }
}

// PAR-11: C# and PHP `foreach_statement` is a loop and must score like the
// other loop spellings (base 1 + 1). The counter's list knew `for_statement`
// and `for_in_statement` but not the C#/PHP name.
TEST(LanguageExtractionTest, ComplexityCountsForeachLoops) {
    struct Case {
        Language lang;
        std::string_view ext;
        std::string_view src;
        std::string_view fn;
    };
    const Case cases[] = {
        {Language::CSharp, ".cs",
         "class K {\n"
         "  void F(int[] xs) {\n"
         "    foreach (var x in xs) { G(x); }\n"
         "  }\n"
         "  void G(int x) {}\n"
         "}\n",
         "F"},
        {Language::PHP, ".php",
         "<?php\n"
         "function f($xs) { foreach ($xs as $x) { g($x); } }\n"
         "function g($x) {}\n",
         "f"},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.ext);
        if (!parse(c.lang, c.src)) {
            ADD_FAILURE() << c.ext << " parser unavailable";
            continue;
        }
        auto r = extract(c.lang, c.ext, c.src,
                         std::string("cx") + std::string(c.ext));
        const Symbol* s = find_symbol(r, c.fn);
        ASSERT_NE(s, nullptr) << c.ext << " " << c.fn;
        int cc = -1;
        for (const auto& [key, cx] : r.complexity) {
            if (key.line == s->line && key.column == s->column) cc = cx;
        }
        EXPECT_EQ(cc, 2) << c.ext << " " << c.fn;
    }
}

// Pins Ruby `module` extraction, which is served by the shared "module" /
// "mod_item" branch. A second, later `.rb`-gated branch used to sit behind it
// calling a byte-identical extract_ruby_module; this test is the guard that the
// surviving branch really does cover Ruby.
TEST(LanguageExtractionTest, RubyModuleExtraction) {
    auto tree = parse(Language::Ruby, kRubySrc);
    if (!tree) {
        GTEST_SKIP() << "Ruby parser unavailable";
    }

    auto r = extract(Language::Ruby, ".rb", kRubySrc, "animals.rb");

    const Symbol* animals = find_symbol(r, "Animals");
    ASSERT_NE(animals, nullptr) << "module Animals must be extracted";
    EXPECT_EQ(animals->type, SymbolType::Module);
    EXPECT_EQ(animals->line, 3);
}

// ---------------------------------------------------------------------------
// Fallback / unknown language
// ---------------------------------------------------------------------------

TEST(LanguageExtractionTest, FallbackForUnknownExtension) {
    // Parsing with an unrecognized extension should not crash
    Language lang;
    bool found = language_from_extension(".xyz", lang);
    EXPECT_FALSE(found);

    // If we try to parse with a known language but wrong extension,
    // extraction should still work based on node types
    constexpr std::string_view src = "function hello() {}\n";
    auto tree = parse(Language::JavaScript, src);
    ASSERT_NE(tree.get(), nullptr);

    UnifiedExtractor ue;
    ue.init(src, 1, ".unknown", "test.unknown");
    ue.extract(tree.get());
    auto r = ue.get_results();

    // Should still extract the function via node type matching
    EXPECT_NE(find_symbol(r, "hello"), nullptr);
}

// ---------------------------------------------------------------------------
// Scope-based receiver-type resolution (SCIP base case): each language's
// reference handler must emit method calls as receiver-type-qualified
// `Type.method` Call refs when the receiver's type is locally known.
// ---------------------------------------------------------------------------

// True if a Call reference named exactly `name` was extracted.
bool has_call_ref(const ExtractionResults& r, std::string_view name) {
    for (const auto& ref : r.references) {
        if (ref.type == ReferenceType::Call && ref.referenced_name == name)
            return true;
    }
    return false;
}

TEST(ScopeTypeResolution, CppQualifiesPointerAndValueReceivers) {
    constexpr std::string_view src = R"(struct A {
    void run() { this->helpA(); }
    void helpA() {}
};
void go() {
    A a;
    a.run();
    A* p = new A();
    p->run();
})";
    auto r = extract(Language::Cpp, ".cpp", src, "m.cpp");
    EXPECT_TRUE(has_call_ref(r, "A.helpA"));  // this->
    EXPECT_TRUE(has_call_ref(r, "A.run"));    // value `A a` and pointer `A* p`
}

TEST(ScopeTypeResolution, JavaQualifiesReceiverAndThis) {
    constexpr std::string_view src = R"(class A {
    void run() { helpA(); }
    void helpA() {}
}
class Main {
    void go() { A a = new A(); a.run(); }
})";
    auto r = extract(Language::Java, ".java", src, "M.java");
    EXPECT_TRUE(has_call_ref(r, "A.helpA"));  // this-qualified bare call
    EXPECT_TRUE(has_call_ref(r, "A.run"));    // typed-local receiver
}

TEST(ScopeTypeResolution, CSharpQualifiesReceiverAndThis) {
    constexpr std::string_view src = R"(class A {
    void run() { helpA(); }
    void helpA() {}
}
class Main {
    void go() { A a = new A(); a.run(); }
})";
    auto r = extract(Language::CSharp, ".cs", src, "M.cs");
    EXPECT_TRUE(has_call_ref(r, "A.helpA"));
    EXPECT_TRUE(has_call_ref(r, "A.run"));
}

TEST(ScopeTypeResolution, RustQualifiesSelfAndLet) {
    constexpr std::string_view src = R"(struct A;
impl A {
    fn run(&self) { self.help_a(); }
    fn help_a(&self) {}
}
fn go() { let a = A; a.run(); })";
    auto r = extract(Language::Rust, ".rs", src, "m.rs");
    EXPECT_TRUE(has_call_ref(r, "A.help_a"));  // self -> impl type
    EXPECT_TRUE(has_call_ref(r, "A.run"));     // let a = A
}

TEST(ScopeTypeResolution, PhpQualifiesThisAndNew) {
    constexpr std::string_view src = R"(<?php
class A {
    function run() { $this->helpA(); }
    function helpA() {}
}
function go() { $a = new A(); $a->run(); })";
    auto r = extract(Language::PHP, ".php", src, "m.php");
    EXPECT_TRUE(has_call_ref(r, "A.helpA"));  // $this -> class
    EXPECT_TRUE(has_call_ref(r, "A.run"));    // $a = new A()
}

TEST(ScopeTypeResolution, KotlinQualifiesThisAndVal) {
    constexpr std::string_view src = R"(class A {
    fun run() { helpA() }
    fun helpA() {}
}
fun go() {
    val a = A()
    a.run()
})";
    auto r = extract(Language::Kotlin, ".kt", src, "m.kt");
    EXPECT_TRUE(has_call_ref(r, "A.helpA"));  // this -> class
    EXPECT_TRUE(has_call_ref(r, "A.run"));    // val a = A()
}

TEST(ScopeTypeResolution, RubyQualifiesReceiverFromNew) {
    constexpr std::string_view src = R"(class A
  def run
    self.help_a
  end
  def help_a
  end
end
def go
  a = A.new
  a.run
end)";
    auto r = extract(Language::Ruby, ".rb", src, "m.rb");
    EXPECT_TRUE(has_call_ref(r, "A.run"));     // a = A.new ; a.run
    EXPECT_TRUE(has_call_ref(r, "A.help_a"));  // self.help_a
}

TEST(ScopeTypeResolution, ZigQualifiesSelfAndConst) {
    constexpr std::string_view src = R"(const A = struct {
    fn run(self: A) void { self.helpA(); }
    fn helpA(self: A) void {}
};
fn go() void {
    const a = A{};
    a.run();
})";
    auto r = extract(Language::Zig, ".zig", src, "m.zig");
    EXPECT_TRUE(has_call_ref(r, "A.helpA"));  // self: A param
    EXPECT_TRUE(has_call_ref(r, "A.run"));    // const a = A{}
}

// ---------------------------------------------------------------------------
// Stage-timing profiler (manual; set LCI_PROFILE_DIR=<path> to run).
// Walks the tree, and for each known-language source file times tree-sitter
// parse vs. UnifiedExtractor extraction vs. a representative trigram pass.
// Reports the per-stage totals, throughput, and the slowest single files so a
// pathological input (huge minified/generated source) is named, not hidden.
// ---------------------------------------------------------------------------
TEST(IndexProfile, StageBreakdown) {
    const char* dir = std::getenv("LCI_PROFILE_DIR");
    if (dir == nullptr) GTEST_SKIP() << "set LCI_PROFILE_DIR to run";

    namespace fs = std::filesystem;
    using clk = std::chrono::steady_clock;
    auto ms = [](clk::duration d) {
        return std::chrono::duration<double, std::milli>(d).count();
    };

    struct FileStat {
        std::string path;
        size_t bytes = 0;
        double parse_ms = 0, extract_ms = 0, trigram_ms = 0;
        size_t symbols = 0, refs = 0;
    };
    std::vector<FileStat> stats;
    double tot_read = 0, tot_parse = 0, tot_extract = 0, tot_trigram = 0;
    size_t tot_bytes = 0, tot_syms = 0, tot_refs = 0;

    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(
             dir, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) break;
        if (!it->is_regular_file(ec) || ec) continue;
        std::string p = it->path().string();
        if (p.find("/.git/") != std::string::npos) continue;
        std::string ext = it->path().extension().string();
        Language lang{};
        if (!language_from_extension(ext, lang)) continue;

        auto t0 = clk::now();
        std::ifstream f(p, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        std::string content = ss.str();
        auto t1 = clk::now();
        if (content.empty()) continue;

        auto tree = parse(lang, content);
        auto t2 = clk::now();
        if (!tree) continue;

        UnifiedExtractor ue;
        ue.init(content, 1, ext, p);
        ue.extract(tree.get());
        auto r = ue.get_results();
        auto t3 = clk::now();

        // Representative trigram pass: 3-byte sliding window into a set.
        std::vector<uint32_t> tris;
        tris.reserve(content.size());
        const auto* b = reinterpret_cast<const uint8_t*>(content.data());
        for (size_t i = 0; i + 2 < content.size(); ++i)
            tris.push_back((uint32_t(b[i]) << 16) | (uint32_t(b[i + 1]) << 8) |
                           uint32_t(b[i + 2]));
        std::sort(tris.begin(), tris.end());
        tris.erase(std::unique(tris.begin(), tris.end()), tris.end());
        auto t4 = clk::now();

        FileStat fsr;
        fsr.path = p;
        fsr.bytes = content.size();
        fsr.parse_ms = ms(t2 - t1);
        fsr.extract_ms = ms(t3 - t2);
        fsr.trigram_ms = ms(t4 - t3);
        fsr.symbols = r.symbols.size();
        fsr.refs = r.references.size();
        tot_read += ms(t1 - t0);
        tot_parse += fsr.parse_ms;
        tot_extract += fsr.extract_ms;
        tot_trigram += fsr.trigram_ms;
        tot_bytes += content.size();
        tot_syms += r.symbols.size();
        tot_refs += r.references.size();
        stats.push_back(std::move(fsr));
    }

    std::map<std::string, std::pair<double, int>> by_ext;  // ext -> {parse,n}
    for (const auto& s : stats) {
        auto e = fs::path(s.path).extension().string();
        by_ext[e].first += s.parse_ms + s.extract_ms;
        by_ext[e].second++;
    }

    double cpu = tot_parse + tot_extract + tot_trigram;
    fprintf(stderr, "\n=== LCI stage profile: %s ===\n", dir);
    fprintf(stderr, "files=%zu  bytes=%.1f MB  symbols=%zu  refs=%zu\n",
            stats.size(), tot_bytes / 1e6, tot_syms, tot_refs);
    fprintf(stderr, "read     : %8.1f ms\n", tot_read);
    fprintf(stderr, "parse(TS): %8.1f ms  (%.1f%% of cpu)\n", tot_parse,
            100 * tot_parse / cpu);
    fprintf(stderr, "extract  : %8.1f ms  (%.1f%% of cpu)\n", tot_extract,
            100 * tot_extract / cpu);
    fprintf(stderr, "trigram  : %8.1f ms  (%.1f%% of cpu)\n", tot_trigram,
            100 * tot_trigram / cpu);
    fprintf(stderr, "throughput: %.1f MB/s parse, %.0f files/s\n",
            tot_bytes / 1e6 / (tot_parse / 1000),
            stats.size() / (cpu / 1000));

    std::sort(stats.begin(), stats.end(), [](const auto& a, const auto& b) {
        return (a.parse_ms + a.extract_ms) > (b.parse_ms + b.extract_ms);
    });
    fprintf(stderr, "--- 12 slowest files (parse+extract) ---\n");
    for (size_t i = 0; i < stats.size() && i < 12; ++i) {
        const auto& s = stats[i];
        fprintf(stderr, "  %7.1f ms  %6.0f KB  p=%5.1f x=%5.1f  %s\n",
                s.parse_ms + s.extract_ms, s.bytes / 1024.0, s.parse_ms,
                s.extract_ms, s.path.c_str());
    }
    fprintf(stderr, "--- by extension (parse+extract ms / file count) ---\n");
    for (const auto& [e, pr] : by_ext)
        fprintf(stderr, "  %-6s %8.1f ms / %d files\n", e.c_str(), pr.first,
                pr.second);
}

// ---------------------------------------------------------------------------
// Extension routing: every dispatch in the extractor must go through the
// case-insensitive language_map classification, not raw ext string compares.
// Extensions like .mjs/.pyi/.hh parse and emit symbols but produced ZERO
// references / type relations / side effects when dispatch compared raw
// extension strings.
// ---------------------------------------------------------------------------

bool has_reference(const ExtractionResults& r, ReferenceType type,
                   std::string_view name) {
    for (const auto& ref : r.references) {
        if (ref.type == type && ref.referenced_name == name) return true;
    }
    return false;
}

TEST(LanguageExtractionTest, MjsEmitsReferences) {
    constexpr std::string_view src = R"(
function helper() {}
export function f() { helper(); }
)";
    auto r = extract(Language::JavaScript, ".mjs", src, "mod.mjs");
    EXPECT_NE(find_symbol(r, "helper"), nullptr);
    EXPECT_TRUE(has_reference(r, ReferenceType::Call, "helper"));
}

TEST(LanguageExtractionTest, PyiImportProducesReferences) {
    constexpr std::string_view src = "import os\n";
    auto r = extract(Language::Python, ".pyi", src, "stub.pyi");
    // The import must route to the Python import extractor (previously it
    // fell into extract_js_import, which reads a `source` field the Python
    // grammar does not have).
    bool saw_os_import = false;
    for (const auto& imp : r.imports) {
        // extract_python_import records the full statement text as the path.
        if (imp.path == "import os") saw_os_import = true;
    }
    EXPECT_TRUE(saw_os_import);
    EXPECT_FALSE(r.references.empty());
}

TEST(LanguageExtractionTest, HhHeaderEmitsReferences) {
    constexpr std::string_view src = R"(
inline void helper() {}
inline void f() { helper(); }
)";
    auto r = extract(Language::Cpp, ".hh", src, "lib.hh");
    EXPECT_TRUE(has_reference(r, ReferenceType::Call, "helper"));
}

TEST(LanguageExtractionTest, ExtensionMatchIsCaseInsensitive) {
    constexpr std::string_view src = "def helper():\n    pass\n\ndef f():\n    helper()\n";
    auto r = extract(Language::Python, ".PY", src, "MOD.PY");
    EXPECT_NE(find_symbol(r, "helper"), nullptr);
    EXPECT_TRUE(has_reference(r, ReferenceType::Call, "helper"));
}

TEST(LanguageExtractionTest, KotlinObjectDeclarationEmitsSymbol) {
    // tree-sitter-kotlin exposes no `name` field on object_declaration; the
    // name must be recovered from the type_identifier child (the same
    // fieldless-grammar pattern class_declaration already uses).
    constexpr std::string_view src = R"(
object Database {
    fun connect() {}
}
)";
    auto r = extract(Language::Kotlin, ".kt", src, "db.kt");
    if (r.symbols.empty() && r.references.empty() && r.blocks.empty()) {
        GTEST_SKIP() << "Kotlin parser unavailable";
    }
    const Symbol* db = find_symbol(r, "Database");
    ASSERT_NE(db, nullptr);
    EXPECT_EQ(db->type, SymbolType::Object);
}

// PAR-12 part 1: per-language symbol kinds the dispatch tables never
// reached. These pin the extractor contract in the per-language suite; the
// conformance suite owns the kind+line matrix.
TEST(LanguageExtractionTest, CTypedefAliasIsSymbol) {
    constexpr std::string_view src = R"(typedef struct Point { int x; } Point;
typedef int myint;
)";
    auto r = extract(Language::C, ".c", src, "types.c");
    const Symbol* point_alias = nullptr;
    for (const auto& s : r.symbols) {
        if (s.name == "Point" && s.type == SymbolType::Type) point_alias = &s;
    }
    ASSERT_NE(point_alias, nullptr);
    EXPECT_EQ(point_alias->line, 1);
    const Symbol* myint = find_symbol(r, "myint");
    ASSERT_NE(myint, nullptr);
    EXPECT_EQ(myint->type, SymbolType::Type);
    EXPECT_EQ(myint->line, 2);
}

TEST(LanguageExtractionTest, RustItemKindsAreSymbols) {
    constexpr std::string_view src = R"(type Alias = i32;
const MAX: i32 = 1;
static GLOBAL: i32 = 2;
union U { a: i32, b: f32 }
macro_rules! my_macro { () => {} }
trait Foo { fn method(&self, x: i32) -> i32; }
use std::fmt;
)";
    auto r = extract(Language::Rust, ".rs", src, "items.rs");
    ASSERT_NE(find_symbol(r, "Alias"), nullptr);
    EXPECT_EQ(find_symbol(r, "Alias")->type, SymbolType::Type);
    ASSERT_NE(find_symbol(r, "MAX"), nullptr);
    EXPECT_EQ(find_symbol(r, "MAX")->type, SymbolType::Constant);
    ASSERT_NE(find_symbol(r, "GLOBAL"), nullptr);
    EXPECT_EQ(find_symbol(r, "GLOBAL")->type, SymbolType::Variable);
    ASSERT_NE(find_symbol(r, "U"), nullptr);
    EXPECT_EQ(find_symbol(r, "U")->type, SymbolType::Struct);
    ASSERT_NE(find_symbol(r, "my_macro"), nullptr);
    EXPECT_EQ(find_symbol(r, "my_macro")->type, SymbolType::Function);

    const Symbol* method = find_symbol(r, "method");
    ASSERT_NE(method, nullptr);
    EXPECT_EQ(method->type, SymbolType::Method);
    EXPECT_TRUE(method->declaration_only);

    // A `use` alias is an import, not a symbol.
    EXPECT_EQ(find_symbol(r, "fmt"), nullptr);
}

TEST(LanguageExtractionTest, KotlinFileAndClassPropertiesAreSymbols) {
    constexpr std::string_view src = R"(class Foo {
    val prop: Int = 1
    companion object {
        val c: Int = 2
    }
}
typealias MyInt = Int
const val TOP: Int = 9
val top: Int = 3
fun f() { val local: Int = 4 }
)";
    auto r = extract(Language::Kotlin, ".kt", src, "props.kt");

    const Symbol* prop = find_symbol(r, "prop");
    ASSERT_NE(prop, nullptr);
    EXPECT_EQ(prop->type, SymbolType::Property);
    EXPECT_EQ(prop->line, 2);

    const Symbol* companion = find_symbol(r, "Companion");
    ASSERT_NE(companion, nullptr);
    EXPECT_EQ(companion->type, SymbolType::Companion);

    const Symbol* c = find_symbol(r, "c");
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(c->type, SymbolType::Property);
    EXPECT_EQ(c->line, 4);

    const Symbol* alias = find_symbol(r, "MyInt");
    ASSERT_NE(alias, nullptr);
    EXPECT_EQ(alias->type, SymbolType::Type);

    ASSERT_NE(find_symbol(r, "TOP"), nullptr);
    EXPECT_EQ(find_symbol(r, "TOP")->type, SymbolType::Constant);
    ASSERT_NE(find_symbol(r, "top"), nullptr);
    EXPECT_EQ(find_symbol(r, "top")->type, SymbolType::Variable);

    // A function-local `val` is not a top-level symbol.
    EXPECT_EQ(find_symbol(r, "local"), nullptr);
}

// Two one-line functions on distinct columns of the same line must not
// collide in the side-effect analyzer's file:line:column-keyed result map.
// unified_extractor.cpp's begin_function() call omitted the start column
// (always passed 0), so both functions' results landed under the same key
// and the second silently clobbered the first.
TEST(LanguageExtractionTest, CppOneLinerFunctionsOnSameLineDoNotCollide) {
    constexpr std::string_view src =
        "void first() { int x = 1; } void second() { int y = 2; }\n";

    auto tree = parse(Language::Cpp, src);
    ASSERT_NE(tree, nullptr);

    SideEffectAnalyzer analyzer("cpp");
    UnifiedExtractor ue;
    ue.init(src, 1, ".cpp", "oneliners.cpp");
    ue.set_side_effect_sink(&analyzer);
    ue.extract(tree.get());

    auto results = analyzer.take_results();
    EXPECT_EQ(results.size(), 2u)
        << "expected two distinct side-effect entries (one per function), "
           "got "
        << results.size()
        << " -- the second one-liner's column-0 key clobbered the first's";
}

// ---------------------------------------------------------------------------
// C, C++ and C#: an `#if` inside a declaration
// ---------------------------------------------------------------------------

int count_named(const ExtractionResults& r, std::string_view name) {
    return static_cast<int>(
        std::count_if(r.symbols.begin(), r.symbols.end(),
                      [&](const Symbol& s) { return s.name == name; }));
}

// After serilog's ILogger: a default body, or none.
TEST(LanguageExtractionTest, CSharpInterfaceWithBodiesUnderIf) {
    constexpr std::string_view src =
        "public interface ILogger\n"                                  // 1
        "{\n"                                                         // 2
        "    ILogger ForContext(string name)\n"                       // 3
        "#if FEATURE_DEFAULT_INTERFACE\n"                             // 4
        "        => new Logger().ForContext(name)\n"                  // 5
        "#endif\n"                                                    // 6
        "    ;\n"                                                     // 7
        "    void Write(string text)\n"                               // 8
        "#if FEATURE_DEFAULT_INTERFACE\n"                             // 9
        "    {\n"                                                     // 10
        "        Send(text);\n"                                       // 11
        "    }\n"                                                     // 12
        "#else\n"                                                     // 13
        "    ;\n"                                                     // 14
        "#endif\n"                                                    // 15
        "    void Flush();\n"                                         // 16
        "}\n";
    auto r = extract(Language::CSharp, ".cs", src, "ILogger.cs");

    const Symbol* logger = find_symbol(r, "ILogger");
    ASSERT_NE(logger, nullptr);
    EXPECT_EQ(logger->type, SymbolType::Interface);
    EXPECT_EQ(logger->line, 1);
    EXPECT_EQ(logger->end_line, 17);
    const std::pair<std::string_view, int> methods[] = {
        {"ForContext", 3}, {"Write", 8}, {"Flush", 16}};
    for (const auto& [name, line] : methods) {
        const Symbol* method = find_symbol(r, name);
        ASSERT_NE(method, nullptr) << name;
        EXPECT_EQ(method->type, SymbolType::Method) << name;
        EXPECT_EQ(method->line, line) << name;
        EXPECT_EQ(count_named(r, name), 1) << name;
    }
    EXPECT_TRUE(std::any_of(
        r.references.begin(), r.references.end(), [](const Reference& ref) {
            return ref.line == 11 && ref.referenced_name.ends_with("Send");
        }));
}

// After serilog's LevelOverrideMap and Matching.
TEST(LanguageExtractionTest, CSharpParameterAndAttributeUnderIf) {
    constexpr std::string_view src =
        "class Map\n"                          // 1
        "{\n"                                  // 2
        "    public void Find(\n"              // 3
        "#if FEATURE_SPAN\n"                   // 4
        "        ReadOnlySpan<char> name,\n"   // 5
        "#else\n"                              // 6
        "        string name,\n"               // 7
        "#endif\n"                             // 8
        "        int level)\n"                 // 9
        "    {\n"                              // 10
        "    }\n"                              // 11
        "#if FEATURE_TRIM\n"                   // 12
        "    [Unconditional(\"a\")]\n"         // 13
        "#endif\n"                             // 14
        "    public void Clear() { }\n"        // 15
        "}\n";
    auto r = extract(Language::CSharp, ".cs", src, "Map.cs");

    const Symbol* map = find_symbol(r, "Map");
    ASSERT_NE(map, nullptr);
    EXPECT_EQ(map->type, SymbolType::Class);
    EXPECT_EQ(map->end_line, 16);
    const Symbol* find = find_symbol(r, "Find");
    ASSERT_NE(find, nullptr);
    EXPECT_EQ(find->type, SymbolType::Method);
    EXPECT_EQ(find->line, 3);
    EXPECT_EQ(find->end_line, 11);
    const Symbol* clear = find_symbol(r, "Clear");
    ASSERT_NE(clear, nullptr);
    EXPECT_EQ(clear->type, SymbolType::Method);
    EXPECT_EQ(clear->line, 15);
}

// After ninja's disk_interface.cc and util.cc.
TEST(LanguageExtractionTest, CppBodiesUnderIf) {
    constexpr std::string_view src =
        "Disk::Disk()\n"                             // 1
        "#ifdef _WIN32\n"                            // 2
        ": cache_(false) {\n"                        // 3
        "  Probe();\n"                               // 4
        "}\n"                                        // 5
        "#else\n"                                    // 6
        "{}\n"                                       // 7
        "#endif\n"                                   // 8
        "\n"                                         // 9
        "int Disk::Stat(const char* path) const {\n" // 10
        "#ifdef LARGE\n"                             // 11
        "  if (stat64(path) < 0) {\n"                // 12
        "#else\n"                                    // 13
        "  if (stat(path) < 0) {\n"                  // 14
        "#endif\n"                                   // 15
        "    return -1;\n"                           // 16
        "  }\n"                                      // 17
        "  return 0;\n"                              // 18
        "}\n"                                        // 19
        "void After() {}\n";                         // 20
    auto r = extract(Language::Cpp, ".cc", src, "disk.cc");

    const std::tuple<std::string_view, int, int> functions[] = {
        {"Disk::Disk", 1, 5}, {"Disk::Stat", 10, 19}, {"After", 20, 20}};
    for (const auto& [name, line, end_line] : functions) {
        const Symbol* function = find_symbol(r, name);
        ASSERT_NE(function, nullptr) << name;
        EXPECT_EQ(function->line, line) << name;
        EXPECT_EQ(function->end_line, end_line) << name;
        EXPECT_EQ(count_named(r, name), 1) << name;
    }
}

// The branches after the first keep what the grammar reads in them, once, in
// the order of the text.
TEST(LanguageExtractionTest, CppOtherBranchesKeepTheirSymbols) {
    constexpr std::string_view src =
        "#ifdef _WIN32\n"              // 1
        "void OnlyWindows() {}\n"      // 2
        "#elif defined(__APPLE__)\n"   // 3
        "void OnlyApple() {}\n"        // 4
        "#else\n"                      // 5
        "#if 1\n"                      // 6
        "void OnlyUnix() { Sync(); }\n"  // 7
        "#endif\n"                     // 8
        "#endif\n"                     // 9
        "int Read(int f)\n"            // 10
        "#ifdef _WIN32\n"              // 11
        "{ return 1; }\n"              // 12
        "#else\n"                      // 13
        "{ return 2; }\n"              // 14
        "#endif\n"                     // 15
        "void Last() {}\n";            // 16
    auto r = extract(Language::Cpp, ".cc", src, "io.cc");

    std::vector<std::string> functions;
    for (const auto& s : r.symbols) {
        if (s.type == SymbolType::Function) functions.push_back(s.name);
    }
    EXPECT_EQ(functions,
              (std::vector<std::string>{"OnlyWindows", "OnlyApple", "OnlyUnix",
                                        "Read", "Last"}));
    EXPECT_EQ(std::count_if(r.references.begin(), r.references.end(),
                            [](const Reference& ref) {
                                return ref.referenced_name == "Sync";
                            }),
              1);
    EXPECT_EQ(std::count_if(r.scopes.begin(), r.scopes.end(),
                            [](const ScopeInfo& s) {
                                return s.type == ScopeType::File;
                            }),
              1);
}

// After jemalloc's background_thread.c: without the `#else` the macro bodies run
// on into the next function.
TEST(LanguageExtractionTest, CppFunctionNextToAnErrorThatStaysIsKept) {
    constexpr std::string_view src =
        "#ifndef THREADS\n"                       // 1
        "bool create(int a) NOT_REACHED\n"        // 2
        "bool enable(int a) NOT_REACHED\n"        // 3
        "#undef NOT_REACHED\n"                    // 4
        "#else\n"                                 // 5
        "static bool enabled;\n"                  // 6
        "static void info_init(int a) {\n"        // 7
        "#ifdef A\n"                              // 8
        "  if (a) {\n"                            // 9
        "#else\n"                                 // 10
        "  if (!a) {\n"                           // 11
        "#endif\n"                                // 12
        "  }\n"                                   // 13
        "}\n"                                     // 14
        "#endif\n"                                // 15
        "bool\n"                                  // 16
        "boot(void) {\n"                          // 17
        "  return false;\n"                       // 18
        "}\n";
    auto r = extract(Language::C, ".c", src, "thread.c");
    const Symbol* boot = find_symbol(r, "boot");
    ASSERT_NE(boot, nullptr);
    EXPECT_EQ(boot->line, 16);
    EXPECT_EQ(count_named(r, "boot"), 1);
}

// After serilog's ILogger. The text of line 10 alone reads as a constructor
// named Write; an error in another place must not bring that back. The misreading
// depends on the length of the names.
TEST(LanguageExtractionTest, CSharpMisreadNamesStayOutBesideAnotherError) {
    constexpr std::string_view src =
        "public interface ILogger\n"
        "{\n"
        "    void Write<T>(LogEventLevel level, string messageTemplate, T propertyValue)\n"
        "    {\n"
        "    }\n"
        "    void Verbose(string messageTemplate)\n"
        "    ;\n"
        "    void Error<T>(string messageTemplate, T propertyValue)\n"
        "#if FEATURE_DEFAULT_INTERFACE\n"
        "        => Write(LogEventLevel.Error, messageTemplate, propertyValue)\n"
        "#endif\n"
        "    ;\n"
        "    void Flush();\n"
        "}\n"
        "class Other {\n"
        "    void N() { int x = = 1; }\n"
        "}\n";
    auto r = extract(Language::CSharp, ".cs", src, "ILogger.cs");
    std::vector<std::string> named;
    for (const Symbol& symbol : r.symbols) {
        if (symbol.type == SymbolType::Method ||
            symbol.type == SymbolType::Constructor ||
            symbol.type == SymbolType::Function) {
            named.push_back(symbol.name + ":" + std::to_string(symbol.line));
        }
    }
    EXPECT_EQ(named, (std::vector<std::string>{"Write:3", "Verbose:6",
                                               "Error:8", "Flush:13", "N:16"}));
}

// Without the `#else` the `int x =` goes on to line 13, and boot starts at 14.
TEST(LanguageExtractionTest, CppFunctionThatStartsElsewhereIsListedOnce) {
    constexpr std::string_view src =
        "#if 0\n"
        "int x =\n"
        "#else\n"
        "static void info_init(int a) {\n"
        "#ifdef A\n"
        "  if (a) {\n"
        "#else\n"
        "  if (!a) {\n"
        "#endif\n"
        "  }\n"
        "}\n"
        "#endif\n"
        "Status\n"
        "boot(void) {\n"
        "  return 0;\n"
        "}\n";
    auto r = extract(Language::C, ".c", src, "thread.c");
    EXPECT_EQ(count_named(r, "boot"), 1);
}

TEST(LanguageExtractionTest, CSharpIfAfterAByteOrderMark) {
    constexpr std::string_view src =
        "\xEF\xBB\xBF"
        "#if !NETSTANDARD1_0\n"
        "public class Map\n"
        "{\n"
        "    public void Find(\n"
        "#if SPAN\n"
        "        ReadOnlySpan<char> name\n"
        "#else\n"
        "        string name\n"
        "#endif\n"
        "    ) { }\n"
        "}\n"
        "#endif\n";
    auto r = extract(Language::CSharp, ".cs", src, "Map.cs");
    const Symbol* find = find_symbol(r, "Find");
    ASSERT_NE(find, nullptr);
    EXPECT_EQ(find->line, 4);
}

// `#elem` in a macro is no `#else`.
TEST(LanguageExtractionTest, CppMacroLinesAreNoDirectives) {
    constexpr std::string_view src =
        "#ifndef HEADER_H\n"
        "#define HEADER_H\n"
        "#define STR_ELEM(elem) \\\n"
        "    #elem\n"
        "#define STR_ELSE(else) \\\n"
        "    #else\n"
        "void foo(\n"
        "#ifdef A\n"
        "    int x\n"
        "#else\n"
        "    long x\n"
        "#endif\n"
        ") {}\n"
        "#endif\n";
    auto r = extract(Language::Cpp, ".h", src, "header.h");
    const Symbol* foo = find_symbol(r, "foo");
    ASSERT_NE(foo, nullptr);
    EXPECT_EQ(foo->line, 7);
}

// `shapes` has the entry of a function at its index in `complexity`.
TEST(LanguageExtractionTest, CppShapesStayWithTheirFunctionsBesideIf) {
    constexpr std::string_view src =
        "#ifdef A\n"
        "int one(int a) { return a; }\n"
        "#else\n"
        "int two(int a) { if (a) { if (a > 1) { return 1; } } return 0; }\n"
        "#endif\n"
        "void cut(\n"
        "#ifdef A\n"
        "    int x\n"
        "#else\n"
        "    long x\n"
        "#endif\n"
        ") { if (x) { x = 0; } }\n";
    auto r = extract(Language::Cpp, ".cpp", src, "shapes.cpp");
    ASSERT_NE(find_symbol(r, "cut"), nullptr);
    ASSERT_EQ(r.shapes.size(), r.complexity.size());
    const auto cognitive_at = [&](int line) {
        for (std::size_t i = 0; i < r.complexity.size(); ++i) {
            if (r.complexity[i].first.line == line) return r.shapes[i].cognitive;
        }
        return -1;
    };
    EXPECT_EQ(cognitive_at(2), 0);
    EXPECT_EQ(cognitive_at(4), 3);
    EXPECT_EQ(cognitive_at(6), 1);
}

TEST(LanguageExtractionTest, CSharpAttributeUnderIfDoesNotMoveTheClass) {
    constexpr std::string_view src =
        "namespace N\n"                         // 1
        "{\n"                                   // 2
        "#if SERIALIZATION\n"                   // 3
        "    [Serializable]\n"                  // 4
        "#endif\n"                              // 5
        "    public class Failure { }\n"        // 6
        "}\n";
    auto r = extract(Language::CSharp, ".cs", src, "Failure.cs");
    const Symbol* failure = find_symbol(r, "Failure");
    ASSERT_NE(failure, nullptr);
    EXPECT_EQ(failure->line, 6);
}

TEST(LanguageExtractionTest, CSharpTypesWithoutABody) {
    constexpr std::string_view src =
        "namespace N;\n"                         // 1
        "class Empty;\n"                         // 2
        "public class A : B;\n"                  // 3
        "abstract class C<T>(int x) : D(x) where T : E;\n"  // 4
        "interface I;\n"                         // 5
        "struct S;\n"                            // 6
        "class After\n"                          // 7
        "{\n"                                    // 8
        "    class Inner;\n"                     // 9
        "    void Run() { }\n"                   // 10
        "}\n";
    auto r = extract(Language::CSharp, ".cs", src, "Empty.cs");

    const std::tuple<std::string_view, SymbolType, int> types[] = {
        {"Empty", SymbolType::Class, 2}, {"A", SymbolType::Class, 3},
        {"C", SymbolType::Class, 4},     {"I", SymbolType::Interface, 5},
        {"S", SymbolType::Struct, 6},    {"After", SymbolType::Class, 7},
        {"Inner", SymbolType::Class, 9}, {"Run", SymbolType::Method, 10}};
    for (const auto& [name, type, line] : types) {
        const Symbol* symbol = find_symbol(r, name);
        ASSERT_NE(symbol, nullptr) << name;
        EXPECT_EQ(symbol->type, type) << name;
        EXPECT_EQ(symbol->line, line) << name;
    }
}

}  // namespace
}  // namespace lci::parser
