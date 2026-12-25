# Makes src/machine/adapter_driver_code.h of driver.c, with VitaSDK's compiler: python build.py [its bin folder]
# The result is in the repository, so that VitaEMU itself builds without VitaSDK. The test
# adapter_driver_source fails when driver.c is a newer one than the code.
import hashlib, os, subprocess, sys, tempfile

here = os.path.dirname(os.path.abspath(__file__))
tools = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.environ.get("VITASDK", "C:/vitasdk"), "bin")
tool = lambda name: os.path.join(tools, "arm-vita-eabi-" + name)

with tempfile.TemporaryDirectory() as scratch:
    elf, image = os.path.join(scratch, "driver.elf"), os.path.join(scratch, "driver.bin")
    subprocess.run([tool("gcc"), "-std=c11", "-mcpu=cortex-a9", "-mthumb", "-mfloat-abi=soft", "-Os", "-fPIE", "-ffreestanding",
                    "-fno-tree-loop-distribute-patterns", "-fno-stack-protector", "-Wall", "-Wextra", "-Wno-strict-prototypes",
                    "-nostdlib", "-nostartfiles", "-Wl,-T," + os.path.join(here, "link.ld"), "-Wl,--build-id=none",
                    "-Wl,-z,max-page-size=4", "-Wl,--no-warn-rwx-segments", "-o", elf, os.path.join(here, "driver.c")], check=True)
    subprocess.run([tool("objcopy"), "-O", "binary", elf, image], check=True)
    code = open(image, "rb").read()
code += bytes(-len(code) % 4)
source = open(os.path.join(here, "driver.c"), "rb").read().replace(b"\r\n", b"\n")
words = [int.from_bytes(code[i:i + 4], "little") for i in range(0, len(code), 4)]
rows = ["    " + " ".join("0x%08X," % word for word in words[i:i + 12]) for i in range(0, len(words), 12)]
with open(os.path.join(here, "../../src/machine/adapter_driver_code.h"), "w", newline="\n") as out:
    out.write("// Made by guest/sd_adapter/build.py from driver.c, which is there. Do not change it here.\n#pragma once\n\n#include <cstdint>\n\n"
              "namespace vitaemu {\n\ninline constexpr char kAdapterDriverSource[] = \"" + hashlib.sha256(source).hexdigest() + "\";\n"
              "inline constexpr std::uint32_t kAdapterDriver[] = {\n" + "\n".join(rows) + "\n};\n\n}  // namespace vitaemu\n")
print(len(code), "bytes")
