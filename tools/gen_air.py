#!/usr/bin/env python3
"""Regenerates engine/shaders/mesh_air.h, the Metal shaders, from mesh.vert
and mesh.frag there. Not part of the build: the result is committed. The
other renderers' are made by gen_shaders.sh and gen_dksh.sh.

There is no Metal source: the GLSL's SPIR-V is translated to AIR, the
Apple Intermediate Representation, which is LLVM IR with functions and
metadata of Apple's, and that is put in the .metallib container Metal loads.
It is the AIR of Metal 2.0, for macOS 10.13, iOS 11 and tvOS 11 and later.

Needs glslangValidator, named by GLSLANG, and LLVM 4.0: Apple's bitcode is
of that age, and systems of then cannot read what a later LLVM writes. The
old wheel of llvmlite has it, whichever Python this runs in:

   pip download llvmlite==0.18.0 --no-deps --only-binary=:all: \\
      --python-version 3.6 --implementation cp --abi cp36m \\
      --platform manylinux1_x86_64

LLVMLITE names the libllvmlite.so in it.
"""

import ctypes
import hashlib
import multiprocessing
import os
import struct
import subprocess
import sys
import tempfile

# Name, triple, SDK version and the container's platform
TARGETS = (
    ("tvos",  "air64-apple-tvos11.0.0",    (14, 2), 0x0001),
    ("ios",   "air64-apple-ios11.0.0",     (14, 2), 0x0001),
    ("macos", "air64-apple-macosx10.13.0", (11, 1), 0x8001),
)

# What a resource is bound to in metal_renderer.c, by descriptor set and
# binding, the push constants being (None, None)
VERTEX_BUFFERS   = {(None, None): 2}
FRAGMENT_BUFFERS = {(0, 0): 0, (1, 2): 1}

LAYOUT = ("e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64"
          "-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64"
          "-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256"
          "-v512:512:512-v1024:1024:1024-n8:16:32")

FUNCTION_ATTRS = (
    '"correctly-rounded-divide-sqrt-fp-math"="false" '
    '"disable-tail-calls"="false" "less-precise-fpmad"="false" '
    '"no-infs-fp-math"="true" "no-jump-tables"="false" '
    '"no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" '
    '"no-trapping-math"="true" "stack-protector-buffer-size"="8" '
    '"unsafe-fp-math"="true" "use-soft-float"="false"')

TEXTURE = "%struct._texture_2d_t addrspace(1)*"
SAMPLER = "%struct._sampler_t addrspace(2)*"
SAMPLE  = ("<4 x float> @air.sample_texture_2d.v4f32(%s nocapture readonly%s, "
           "%s nocapture readonly%s, <2 x float>%s, i1%s, <2 x i32>%s, i1%s, "
           "float%s, i32%s)")


def fail(why):
    sys.exit("gen_air.py: " + why)


# ---- SPIR-V, as much of it as the shaders have ---------------------------

def floatstr(value):
    return "0x%016X" % struct.unpack("<Q", struct.pack("<d", value))


class Type:
    def __init__(self, kind, elem=None, count=0, members=()):
        self.kind    = kind      # void bool int float vector matrix struct ...
        self.elem    = elem
        self.count   = count
        self.members = members

    def ir(self):
        if self.kind == "float":
            return "float"
        if self.kind == "int":
            return "i32"
        if self.kind == "bool":
            return "i1"
        if self.kind == "vector":
            return "<%d x %s>" % (self.count, self.elem.ir())
        if self.kind == "matrix":
            return "[%d x %s]" % (self.count, self.elem.ir())
        fail("no type for " + self.kind)

    def msl(self):
        if self.kind == "vector":
            return self.elem.msl() + str(self.count)
        if self.kind == "matrix":
            return "%s%dx%d" % (self.elem.elem.msl(), self.count,
                                self.elem.count)
        return self.kind

    def size(self):
        if self.kind == "vector":
            return 16 if self.count > 2 else 4 * self.count
        if self.kind == "matrix":
            return self.count * self.elem.size()
        return 4

    def mangled(self):
        return ("Dv%d_f" % self.count) if self.kind == "vector" else "f"


class Shader:
    """One entry point in LLVM IR."""

    def __init__(self, words, name, mode):
        self.entry     = name
        self.mode      = mode
        self.names     = {}
        self.members   = {}
        self.decorate  = {}
        self.offsets   = {}
        self.types     = {}
        self.values    = {}      # id: (type, text), text a list for a matrix
        self.pointers  = {}      # id: (kind, ...)
        self.variables = []
        self.body      = []
        self.declares  = {}
        self.temps     = 0
        self.model     = None
        self.parse(words)

    # -- emitting --

    def temp(self):
        self.temps += 1
        return "%%t%d" % self.temps

    def emit(self, text):
        self.body.append("  " + text)

    def value(self, text, name=None):
        name = name or self.temp()
        self.emit("%s = %s" % (name, text))
        return name

    def call(self, function, result, args, kind="readnone"):
        """args: (type, text)"""
        self.declares[function] = "declare %s @%s(%s) #%d" % (
            result, function, ", ".join(a[0] for a in args),
            1 if kind == "readnone" else 3)
        return self.value("call fast %s @%s(%s) #%d" % (
            result, function, ", ".join("%s %s" % a for a in args),
            1 if kind == "readnone" else 3))

    def splat(self, kind, scalar):
        if kind.kind != "vector":
            return scalar
        one = self.value("insertelement %s undef, float %s, i32 0"
                         % (kind.ir(), scalar))
        return self.value("shufflevector %s %s, %s undef, <%d x i32> "
                          "zeroinitializer"
                          % (kind.ir(), one, kind.ir(), kind.count))

    def dot(self, kind, a, b):
        return self.call("air.dot.v%df32" % kind.count, "float",
                         ((kind.ir(), a), (kind.ir(), b)))

    def op(self, name, kind, a, b):
        return self.value("%s fast %s %s, %s" % (name, kind.ir(), a, b))

    # -- reading --

    def parse(self, words):
        if words[0] != 0x07230203:
            fail("not SPIR-V")
        at = 5
        while at < len(words):
            count = words[at] >> 16
            self.instruction(words[at] & 0xffff, words[at + 1:at + count])
            at += count

    @staticmethod
    def string(words):
        data = struct.pack("<%dI" % len(words), *words)
        return data[:data.index(b"\0")].decode()

    def const(self, ident):
        kind, text = self.values[ident]
        return int(text)

    def instruction(self, code, w):
        handler = getattr(self, "op_%d" % code, None)
        if handler:
            handler(w)
        # Capability, ExtInstImport, MemoryModel, ExecutionMode, Source,
        # FunctionEnd, SelectionMerge, extensions
        elif code not in (17, 11, 14, 16, 3, 4, 10, 56, 247, 330):
            fail("SPIR-V instruction %d is not translated" % code)

    def op_15(self, w):          # EntryPoint
        self.model = {0: "vertex", 4: "fragment"}[w[0]]

    def op_5(self, w):           # Name
        self.names[w[0]] = self.string(w[1:])

    def op_6(self, w):           # MemberName
        self.members[w[0], w[1]] = self.string(w[2:])

    def op_71(self, w):          # Decorate
        self.decorate[w[0], w[1]] = w[2] if len(w) > 2 else True

    def op_72(self, w):          # MemberDecorate
        if w[2] == 35:
            self.offsets[w[0], w[1]] = w[3]
        if w[2] == 11 and w[3] == 0:
            self.decorate[w[0], "position"] = w[1]

    def op_19(self, w):
        self.types[w[0]] = Type("void")

    def op_20(self, w):
        self.types[w[0]] = Type("bool")

    def op_21(self, w):
        self.types[w[0]] = Type("int")

    def op_22(self, w):
        self.types[w[0]] = Type("float")

    def op_23(self, w):
        self.types[w[0]] = Type("vector", self.types[w[1]], w[2])

    def op_24(self, w):
        self.types[w[0]] = Type("matrix", self.types[w[1]], w[2])

    def op_25(self, w):
        self.types[w[0]] = Type("image")

    def op_27(self, w):
        self.types[w[0]] = Type("sampled")

    def op_28(self, w):
        self.types[w[0]] = Type("array", self.types[w[1]])

    def op_30(self, w):
        self.types[w[0]] = Type("struct", None, w[0],
                                [self.types[t] for t in w[1:]])

    def op_32(self, w):
        self.types[w[0]] = Type("pointer", self.types[w[2]], w[1])

    def op_33(self, w):
        self.types[w[0]] = Type("function")

    def op_43(self, w):          # Constant
        kind = self.types[w[0]]
        text = str(w[2]) if kind.kind == "int" else floatstr(
            struct.unpack("<f", struct.pack("<I", w[2]))[0])
        self.values[w[1]] = (kind, text)

    def op_44(self, w):          # ConstantComposite
        kind = self.types[w[0]]
        self.values[w[1]] = (kind, "<" + ", ".join(
            "float " + self.values[v][1] for v in w[2:]) + ">")

    def op_50(self, w):          # SpecConstant: the only one is MODE
        self.values[w[1]] = (self.types[w[0]], str(self.mode))

    def op_52(self, w):          # SpecConstantOp
        if w[2] != 170:
            fail("specialization operation %d is not translated" % w[2])
        self.values[w[1]] = (self.types[w[0]], "true"
            if self.const(w[3]) == self.const(w[4]) else "false")

    # -- variables --

    INPUT, OUTPUT, UNIFORM, PUSH, FUNCTION, CONSTANT = 1, 3, 2, 9, 7, 0

    def op_59(self, w):          # Variable
        kind    = self.types[w[0]].elem
        ident   = w[1]
        storage = w[2]
        name    = self.names.get(ident, "v%d" % ident)
        if storage == self.FUNCTION:
            slot = "%%v%d" % ident
            self.emit("%s = alloca %s, align 16" % (slot, kind.ir()))
            self.pointers[ident] = ("slot", kind, slot)
            return
        self.variables.append((ident, storage, kind, name))
        if storage == self.OUTPUT and kind.kind != "struct":
            self.pointers[ident] = ("slot", kind, "%%out%d" % ident)
        elif storage == self.OUTPUT:
            self.pointers[ident] = ("block", kind, "%%out%d" % ident)
        elif storage == self.INPUT:
            self.pointers[ident] = ("input", kind, "%%arg%d" % ident)
        elif storage == self.CONSTANT:
            self.pointers[ident] = ("texture", kind, ident)
        else:
            self.pointers[ident] = ("buffer", kind, "%%arg%d" % ident)

    def op_65(self, w):          # AccessChain
        kind       = self.types[w[0]].elem
        base       = self.pointers[w[2]]
        index      = [self.const(i) for i in w[3:]]
        if base[0] == "block":
            if index != [self.decorate[base[1].count, "position"]]:
                fail("a built-in output other than the position")
            self.pointers[w[1]] = ("slot", kind, base[2])
        elif base[0] == "buffer":
            place = self.value(
                "getelementptr inbounds %%b%d, %%b%d addrspace(1)* %s, i64 0, "
                "%s" % (base[1].count, base[1].count, base[2],
                        ", ".join("i32 %d" % i for i in index)))
            self.pointers[w[1]] = ("memory", kind, place)
        elif base[0] == "slot" and len(index) == 1:
            self.pointers[w[1]] = ("element", kind, base, index[0])
        else:
            fail("an access chain into " + base[0])

    def op_61(self, w):          # Load
        kind    = self.types[w[0]]
        pointer = self.pointers[w[2]]
        if pointer[0] == "texture":
            self.pointers[w[1]] = pointer
        elif pointer[0] == "input":
            self.values[w[1]] = (kind, pointer[2])
        elif pointer[0] == "slot":
            self.values[w[1]] = (kind, self.value(
                "load %s, %s* %s, align 16" % (kind.ir(), kind.ir(),
                                               pointer[2])))
        elif pointer[0] == "element":
            whole = pointer[2][1]
            value = self.value("load %s, %s* %s, align 16"
                               % (whole.ir(), whole.ir(), pointer[2][2]))
            self.values[w[1]] = (kind, self.value(
                "extractelement %s %s, i32 %d" % (whole.ir(), value,
                                                  pointer[3])))
        elif kind.kind == "matrix":
            columns = []
            for i in range(kind.count):
                place = self.value(
                    "getelementptr inbounds %s, %s addrspace(1)* %s, i64 0, "
                    "i64 %d" % (kind.ir(), kind.ir(), pointer[2], i))
                columns.append(self.value(
                    "load %s, %s addrspace(1)* %s, align 16"
                    % (kind.elem.ir(), kind.elem.ir(), place)))
            self.values[w[1]] = (kind, columns)
        else:
            self.values[w[1]] = (kind, self.value(
                "load %s, %s addrspace(1)* %s, align %d"
                % (kind.ir(), kind.ir(), pointer[2], kind.size())))

    def op_62(self, w):          # Store
        pointer    = self.pointers[w[0]]
        kind, text = self.values[w[1]]
        if pointer[0] != "slot":
            fail("a store to " + pointer[0])
        self.emit("store %s %s, %s* %s, align 16"
                  % (kind.ir(), text, kind.ir(), pointer[2]))

    # -- values --

    def result(self, w, text):
        self.values[w[1]] = (self.types[w[0]], text)

    def binary(self, w, name):
        kind = self.types[w[0]]
        self.result(w, self.op(name, kind, self.values[w[2]][1],
                               self.values[w[3]][1]))

    def op_129(self, w):
        self.binary(w, "fadd")

    def op_131(self, w):
        self.binary(w, "fsub")

    def op_133(self, w):
        self.binary(w, "fmul")

    def op_127(self, w):         # FNegate
        kind = self.types[w[0]]
        zero = floatstr(-0.0)
        if kind.kind == "vector":
            zero = "<" + ", ".join(["float " + zero] * kind.count) + ">"
        self.result(w, self.op("fsub", kind, zero, self.values[w[2]][1]))

    def op_142(self, w):         # VectorTimesScalar
        kind = self.types[w[0]]
        self.result(w, self.op("fmul", kind, self.values[w[2]][1],
                               self.splat(kind, self.values[w[3]][1])))

    def op_145(self, w):         # MatrixTimesVector
        kind          = self.types[w[0]]
        columns       = self.values[w[2]][1]
        vkind, vector = self.values[w[3]]
        total         = None
        for i, column in enumerate(columns):
            scale = self.value("shufflevector %s %s, %s undef, <%d x i32> <%s>"
                % (vkind.ir(), vector, vkind.ir(), kind.count,
                   ", ".join(["i32 %d" % i] * kind.count)))
            part  = self.op("fmul", kind, column, scale)
            total = part if total is None else self.op("fadd", kind, total,
                                                       part)
        self.result(w, total)

    def op_148(self, w):         # Dot
        kind = self.values[w[2]][0]
        self.result(w, self.dot(kind, self.values[w[2]][1],
                                self.values[w[3]][1]))

    def op_184(self, w):         # FOrdLessThan
        kind = self.values[w[2]][0]
        self.result(w, self.value("fcmp fast olt %s %s, %s"
            % (kind.ir(), self.values[w[2]][1], self.values[w[3]][1])))

    def op_79(self, w):          # VectorShuffle
        kind = self.values[w[2]][0]
        self.result(w, self.value("shufflevector %s %s, %s %s, <%d x i32> <%s>"
            % (kind.ir(), self.values[w[2]][1], kind.ir(),
               self.values[w[3]][1], len(w) - 4,
               ", ".join("i32 %d" % i for i in w[4:]))))

    def op_80(self, w):          # CompositeConstruct
        kind  = self.types[w[0]]
        whole = "undef"
        at    = 0
        for part in w[2:]:
            pkind, text = self.values[part]
            for i in range(pkind.count or 1):
                scalar = text
                if pkind.kind == "vector":
                    scalar = self.value("extractelement %s %s, i32 %d"
                                        % (pkind.ir(), text, i))
                whole = self.value("insertelement %s %s, float %s, i32 %d"
                                   % (kind.ir(), whole, scalar, at))
                at   += 1
        self.result(w, whole)

    def op_81(self, w):          # CompositeExtract
        kind, text = self.values[w[2]]
        if kind.kind != "vector" or len(w) != 4:
            fail("an extract from other than a vector")
        self.result(w, self.value("extractelement %s %s, i32 %d"
                                  % (kind.ir(), text, w[3])))

    def op_87(self, w):          # ImageSampleImplicitLod
        ident = self.pointers[w[2]][2]
        self.declares["air.sample_texture_2d.v4f32"] = "declare " \
            + SAMPLE % (TEXTURE, "", SAMPLER, "", "", "", "", "", "", "") \
            + " #2"
        self.result(w, self.value("call fast " + SAMPLE % (
            TEXTURE, " %%arg%d" % ident, SAMPLER, " %%samp%d" % ident,
            " " + self.values[w[3]][1], " true", " zeroinitializer", " false",
            " 0.0", " 0") + " #2"))

    def op_12(self, w):          # ExtInst
        kind = self.types[w[0]]
        ir   = kind.ir()
        code = w[3]
        args = [self.values[v][1] for v in w[4:]]
        tail = ("v%d" % kind.count if kind.kind == "vector" else "") + "f32"
        if code == 69:           # Normalize
            length = self.call("air.fast_rsqrt.f32", "float",
                               (("float", self.dot(kind, args[0], args[0])),))
            text   = self.op("fmul", kind, args[0], self.splat(kind, length))
        elif code == 71:         # Reflect
            twice  = self.op("fmul", kind.elem, floatstr(2.0),
                             self.dot(kind, args[1], args[0]))
            text   = self.op("fsub", kind, args[0], self.op("fmul", kind,
                             args[1], self.splat(kind, twice)))
        elif code == 32:         # InverseSqrt
            text = self.call("air.fast_rsqrt." + tail, ir, ((ir, args[0]),))
        elif code == 26:         # Pow
            text = self.call("air.fast_pow." + tail, ir,
                             ((ir, args[0]), (ir, args[1])))
        elif code == 43:         # FClamp
            text = self.call("air.fast_clamp." + tail, ir,
                             tuple((ir, a) for a in args))
        elif code == 46:         # FMix
            text = self.call("air.mix." + tail, ir,
                             tuple((ir, a) for a in args))
        elif code == 49 and kind.kind == "float":   # SmoothStep
            span = self.op("fsub", kind, args[1], args[0])
            t    = self.op("fdiv", kind, self.op("fsub", kind, args[2],
                                                 args[0]), span)
            t    = self.call("air.fast_clamp.f32", "float", ((ir, t),
                             (ir, floatstr(0.0)), (ir, floatstr(1.0))))
            text = self.op("fmul", kind, self.op("fmul", kind, t, t),
                           self.op("fsub", kind, floatstr(3.0),
                                   self.op("fmul", kind, floatstr(2.0), t)))
        else:
            fail("extended instruction %d is not translated" % code)
        self.result(w, text)

    # -- flow --

    def op_54(self, w):
        pass

    def op_248(self, w):         # Label
        self.body.append("b%d:" % w[0])

    def op_249(self, w):         # Branch
        self.emit("br label %%b%d" % w[0])

    def op_250(self, w):         # BranchConditional
        self.emit("br i1 %s, label %%b%d, label %%b%d"
                  % (self.values[w[0]][1], w[1], w[2]))

    def op_245(self, w):         # Phi
        kind = self.types[w[0]]
        self.result(w, self.value("phi %s %s" % (kind.ir(), ", ".join(
            "[ %s, %%b%d ]" % (self.values[w[i]][1], w[i + 1])
            for i in range(2, len(w), 2)))))

    def op_252(self, w):         # Kill
        self.declares["air.discard_fragment"] = \
            "declare void @air.discard_fragment() #3"
        self.emit("call void @air.discard_fragment() #3")
        self.emit("ret <4 x float> zeroinitializer")

    def op_253(self, w):         # Return
        self.emit("br label %leave")

    # -- the module --

    def arguments(self):
        """(IR type, name, metadata) in the order Metal's compiler has them:
        inputs, buffers, textures, samplers"""
        inputs, buffers, textures, samplers, structs = [], [], [], [], []
        def location(v):
            return self.decorate.get((v[0], 30), 0)
        for v in sorted(self.variables, key=location):
            ident, storage, kind, name = v
            if storage != self.INPUT:
                continue
            if self.model == "vertex":
                info = ('!"air.vertex_input", !"air.location_index", i32 %d, '
                        'i32 1, !"generated(__air_placeholder__)"'
                        % location(v))
            else:
                info = ('!"air.fragment_input", !"generated(%d%s%s)", '
                        '!"air.center", !"air.perspective"'
                        % (len(name), name, kind.mangled()))
            inputs.append((kind.ir(), "%%arg%d" % ident, info
                + ', !"air.arg_type_name", !"%s", !"air.arg_name", !"%s"'
                % (kind.msl(), name)))
        for ident, storage, kind, name in self.variables:
            where = (self.decorate.get((ident, 34)),
                     self.decorate.get((ident, 33)))
            if storage in (self.UNIFORM, self.PUSH):
                index  = (VERTEX_BUFFERS if self.model == "vertex"
                          else FRAGMENT_BUFFERS)[where]
                fields = []
                size   = 0
                for i, member in enumerate(kind.members):
                    offset = self.offsets[kind.count, i]
                    if offset != size:
                        fail("a gap in " + name)
                    size  += member.size()
                    fields.append('i32 %d, i32 %d, i32 0, !"%s", !"%s"'
                        % (offset, member.size(), member.msl(),
                           self.members[kind.count, i]))
                structs.append("%%b%d = type { %s }" % (kind.count, ", ".join(
                    m.ir() for m in kind.members)))
                buffers.append((
                    "%%b%d addrspace(1)* nocapture readonly "
                    "dereferenceable(%d)" % (kind.count, size),
                    "%%arg%d" % ident,
                    '!"air.buffer", !"air.buffer_size", i32 %d, '
                    '!"air.location_index", i32 %d, i32 1, !"air.read", '
                    '!"air.struct_type_info", !{%s}, !"air.arg_type_size", '
                    'i32 %d, !"air.arg_type_align_size", i32 16, '
                    '!"air.arg_type_name", !"%s", !"air.arg_name", !"%s"'
                    % (size, index, ", ".join(fields), size,
                       self.names[kind.count], name)))
            elif storage == self.CONSTANT:
                textures.append((TEXTURE + " nocapture readonly",
                    "%%arg%d" % ident,
                    '!"air.texture", !"air.location_index", i32 %d, i32 1, '
                    '!"air.sample", !"air.arg_type_name", '
                    '!"texture2d<float, sample>", !"air.arg_name", !"%s"'
                    % (where[1], name)))
                samplers.append((SAMPLER + " nocapture readonly",
                    "%%samp%d" % ident,
                    '!"air.sampler", !"air.location_index", i32 %d, i32 1, '
                    '!"air.arg_type_name", !"sampler", !"air.arg_name", '
                    '!"%sSampler"' % (where[1], name)))
        return inputs + buffers + textures + samplers, structs

    def outputs(self):
        """(type, slot, metadata), the position first"""
        out = []
        for ident, storage, kind, name in self.variables:
            if storage != self.OUTPUT:
                continue
            if kind.kind == "struct":
                kind = kind.members[self.decorate[kind.count, "position"]]
                out.append((-1, kind, ident, '!"air.position", '
                    '!"air.arg_type_name", !"float4", !"air.arg_name", '
                    '!"position"'))
                continue
            location = self.decorate[ident, 30]
            if self.model == "vertex":
                info = ('!"air.vertex_output", !"generated(%d%s%s)"'
                        % (len(name), name, kind.mangled()))
                info += (', !"air.arg_type_name", !"%s", !"air.arg_name", '
                         '!"%s"' % (kind.msl(), name))
            else:
                info = ('!"air.render_target", i32 %d, i32 0, '
                        '!"air.arg_type_name", !"%s"' % (location, kind.msl()))
            out.append((location, kind, ident, info))
        return [o[1:] for o in sorted(out, key=lambda o: o[0])]

    def attributes(self):
        """The vertex attributes: (name, location, type), for the container"""
        kinds = {"float": 3, "float2": 4, "float3": 5, "float4": 6}
        return [(v[3], self.decorate[v[0], 30], kinds[v[2].msl()])
                for v in sorted(self.variables,
                                key=lambda v: self.decorate.get((v[0], 30), 0))
                if v[1] == self.INPUT] if self.model == "vertex" else []

    def module(self, triple, sdk):
        args, structs = self.arguments()
        outs          = self.outputs()
        first         = self.body.index(next(b for b in self.body
                                             if not b.startswith(" ")))
        result        = outs[0][0].ir() if self.model == "fragment" \
            else "<{ " + ", ".join(o[0].ir() for o in outs) + " }>"
        text  = ['source_filename = "%s"' % self.entry,
                 'target datalayout = "%s"' % LAYOUT,
                 'target triple = "%s"' % triple, ""]
        text += structs
        text += ["%struct._texture_2d_t = type opaque",
                 "%struct._sampler_t = type opaque", "",
                 "define %s @%s(%s) local_unnamed_addr #0 {" % (
                     result, self.entry,
                     ", ".join("%s %s" % a[:2] for a in args))]
        text += [self.body[first]]
        text += ["  %%out%d = alloca %s, align 16" % (o[1], o[0].ir())
                 for o in outs]
        text += self.body[first + 1:]
        text += ["leave:"]
        value = "undef"
        for i, o in enumerate(outs):
            text.append("  %%r%d = load %s, %s* %%out%d, align 16"
                        % (i, o[0].ir(), o[0].ir(), o[1]))
            if self.model == "vertex":
                text.append("  %%s%d = insertvalue %s %s, %s %%r%d, %d" % (
                    i, result, value, o[0].ir(), i, i))
                value = "%%s%d" % i
        text += ["  ret %s %s" % (result, value if self.model == "vertex"
                                  else "%r0"), "}", ""]
        text += sorted(self.declares.values())
        text += ["",
            "attributes #0 = { %snounwind %s }" % (
                "convergent " if self.model == "fragment" else "norecurse ",
                FUNCTION_ATTRS),
            "attributes #1 = { nounwind readnone }",
            "attributes #2 = { argmemonly convergent nounwind readonly }",
            "attributes #3 = { convergent nounwind }", "",
            "!llvm.module.flags = !{!0, !1}",
            "!llvm.ident = !{!2}",
            "!air.version = !{!3}",
            "!air.language_version = !{!4}",
            "!air.compile_options = !{!5, !6, !7}",
            "!air.%s = !{!8}" % self.model,
            '!0 = !{i32 2, !"SDK Version", [2 x i32] [i32 %d, i32 %d]}' % sdk,
            '!1 = !{i32 1, !"wchar_size", i32 4}',
            '!2 = !{!"libretro 3dengine gen_air.py"}',
            "!3 = !{i32 2, i32 0, i32 0}",
            '!4 = !{!"Metal", i32 2, i32 0, i32 0}',
            '!5 = !{!"air.compile.denorms_disable"}',
            '!6 = !{!"air.compile.fast_math_enable"}',
            '!7 = !{!"air.compile.framebuffer_fetch_disable"}',
            "!8 = !{%s (%s)* @%s, !9, !10}" % (result, ", ".join(
                a[0].split("*")[0] + "*" if "*" in a[0] else a[0]
                for a in args), self.entry),
            "!9 = !{%s}" % ", ".join("!{%s}" % o[2] for o in outs),
            "!10 = !{%s}" % ", ".join("!{i32 %d, %s}" % (i, a[2])
                                      for i, a in enumerate(args)), ""]
        return "\n".join(text)


# ---- LLVM ----------------------------------------------------------------

class Llvm:
    PASSES = ("SROA", "InstructionCombining", "CFGSimplification", "GVN",
              "InstructionCombining", "CFGSimplification",
              "DeadCodeElimination")

    def __init__(self, path):
        pointer = ctypes.c_void_p
        string  = ctypes.c_char_p
        size    = ctypes.c_size_t
        self.lib = lib = ctypes.CDLL(path)
        lib.LLVMPY_GetGlobalContext.restype    = pointer
        lib.LLVMPY_ParseAssembly.restype       = pointer
        lib.LLVMPY_ParseAssembly.argtypes      = [
            pointer, string, ctypes.POINTER(string)]
        lib.LLVMPY_VerifyModule.argtypes       = [
            pointer, ctypes.POINTER(string)]
        lib.LLVMPY_CreatePassManager.restype   = pointer
        lib.LLVMPY_RunPassManager.argtypes     = [pointer, pointer]
        lib.LLVMPY_PrintModuleToString.argtypes = [
            pointer, ctypes.POINTER(string)]
        lib.LLVMPY_WriteBitcodeToString.argtypes = [
            pointer, ctypes.POINTER(pointer), ctypes.POINTER(size)]
        lib.LLVMPY_SetCommandLine.argtypes     = [string, string]
        for name in self.PASSES:
            getattr(lib, "LLVMPY_Add%sPass" % name).argtypes = [pointer]
        # Apple's has no index of the metadata
        lib.LLVMPY_SetCommandLine(b"gen_air",
                                  b"-bitcode-mdindex-threshold=1000000")

    def compile(self, text):
        """Bitcode and the text of what is in it"""
        lib    = self.lib
        error  = ctypes.c_char_p()
        module = lib.LLVMPY_ParseAssembly(lib.LLVMPY_GetGlobalContext(),
                                          text.encode(), ctypes.byref(error))
        if not module:
            fail(error.value.decode() + "\n" + text)
        passes = lib.LLVMPY_CreatePassManager()
        for name in self.PASSES:
            getattr(lib, "LLVMPY_Add%sPass" % name)(passes)
        lib.LLVMPY_RunPassManager(passes, module)
        if lib.LLVMPY_VerifyModule(module, ctypes.byref(error)):
            fail(error.value.decode())
        printed = ctypes.c_char_p()
        lib.LLVMPY_PrintModuleToString(module, ctypes.byref(printed))
        data    = ctypes.c_void_p()
        size    = ctypes.c_size_t()
        lib.LLVMPY_WriteBitcodeToString(module, ctypes.byref(data),
                                        ctypes.byref(size))
        printed = printed.value.decode()
        code    = ctypes.string_at(data, size.value)
        # For Apple's systems LLVM puts it in a wrapper of 16 byte units
        if code[:4] != b"\xde\xc0\x17\x0b" or len(code) % 16:
            fail("not wrapped bitcode")
        if "@llvm." in printed or "alloca" in printed:
            fail("something LLVM's own is left\n" + printed)
        return code, printed


def compile_module(job):
    """In a process of its own. There is one LLVM context, and the second
    %struct._texture_2d_t in it gets another name: that name is how Metal
    knows a texture."""
    return Llvm(job[0]).compile(job[1])


# ---- .metallib -----------------------------------------------------------

def tag(name, data):
    return name + struct.pack("<H", len(data)) + data


def sized(data):
    return struct.pack("<I", len(data) + 4) + data


def metallib(functions, platform):
    """functions: (name, 0 for vertex or 1 for fragment, vertex attributes,
    bitcode)"""
    entries = public = private = code = b""
    for name, stage, attributes, blob in functions:
        infos = b""
        if attributes:
            infos += tag(b"VATT", struct.pack("<H", len(attributes))
                + b"".join(a[0].encode() + b"\0"
                           + struct.pack("<H", a[1] | 0x8000)
                           for a in attributes))
            infos += tag(b"VATY", struct.pack("<H", len(attributes))
                + bytes(a[2] for a in attributes))
        entries += sized(tag(b"NAME", name.encode() + b"\0")
            + tag(b"TYPE", bytes([stage]))
            + tag(b"HASH", hashlib.sha256(blob).digest())
            + tag(b"OFFT", struct.pack("<3Q", len(public), len(private),
                                       len(code)))
            + tag(b"VERS", struct.pack("<4H", 2, 0, 2, 0))
            + tag(b"MDSZ", struct.pack("<Q", len(blob))) + b"ENDT")
        public  += sized(infos + b"ENDT")
        private += sized(b"ENDT")
        code    += blob
    start    = 88
    at       = start + 4 + len(entries)
    private += bytes(-(at + len(public) + len(private)) % 16)
    places   = (start, len(entries), at, len(public), at + len(public),
                len(private), at + len(public) + len(private), len(code))
    size     = places[6] + places[7]
    return b"MTLB" + struct.pack("<3H2B2H", platform, 2, 2, 0, 0, 0, 0) \
        + struct.pack("<9Q", size, *places) \
        + struct.pack("<I", len(functions)) + entries + public + private + code


# ---- the header ----------------------------------------------------------

def words(name, data):
    data += bytes(-len(data) % 4)
    values = struct.unpack("<%dI" % (len(data) // 4), data)
    lines  = ["", "static const uint32_t %s[] = {" % name]
    for i in range(0, len(values), 4):
        lines.append("   " + ", ".join("0x%08x" % v for v in values[i:i + 4])
                     + ("," if i + 4 < len(values) else ""))
    return "\n".join(lines + ["};", ""])


def main():
    shaders = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                           "..", "engine", "shaders")
    library = os.environ.get("LLVMLITE")
    if not library:
        fail("LLVMLITE has to name a libllvmlite.so with LLVM 4.0")
    spirv   = {}
    with tempfile.TemporaryDirectory() as temp:
        for name in ("mesh.vert", "mesh.frag"):
            out = os.path.join(temp, name)
            subprocess.run([os.environ.get("GLSLANG", "glslangValidator"),
                            "-V", "-o", out, os.path.join(shaders, name)],
                           check=True, stdout=subprocess.DEVNULL)
            with open(out, "rb") as f:
                data = f.read()
            spirv[name] = struct.unpack("<%dI" % (len(data) // 4), data)

    entries  = [Shader(spirv["mesh.vert"], "mesh_vertex", 0)]
    entries += [Shader(spirv["mesh.frag"], "mesh_fragment%d" % mode, mode)
                for mode in range(4)]
    text     = "/* Generated by tools/gen_air.py from mesh.vert and " \
               "mesh.frag. */\n\n#include <stdint.h>\n" \
               "#include <TargetConditionals.h>\n"
    keep     = sys.argv[1] if len(sys.argv) > 1 else None
    with multiprocessing.Pool(1, maxtasksperchild=1) as pool:
        compiled = pool.map(compile_module, [
            (library, shader.module(target[1], target[2]))
            for target in TARGETS for shader in entries], 1)
    for target, triple, sdk, platform in TARGETS:
        functions = []
        for shader in entries:
            code, printed = compiled.pop(0)
            functions.append((shader.entry, 0 if shader.model == "vertex"
                              else 1, shader.attributes(), code))
            if keep:
                with open(os.path.join(keep, "%s_%s.ll" % (
                        target, shader.entry)), "w") as f:
                    f.write(printed)
        blob  = metallib(functions, platform)
        # TARGET_OS_IPHONE is all of them but macOS
        text += {"tvos": "\n#if TARGET_OS_TV",
                 "ios": "\n#elif TARGET_OS_IPHONE",
                 "macos": "\n#else"}[target]
        text += words("mesh_air", blob)
        if keep:
            with open(os.path.join(keep, target + ".metallib"), "wb") as f:
                f.write(blob)
    text += "\n#endif\n"
    with open(os.path.join(shaders, "mesh_air.h"), "w") as f:
        f.write(text)


main()
