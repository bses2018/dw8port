# Run inside RenderDoc's UI: qrenderdoc.exe --ui-python rd_hot_pixel.py
# Env: RD_CAPTURE, RD_OUT, RD_EVENT (one draw). Finds the brightest pixel of the draw's first
# colour output (RGBA16F/32F), prints it and the pixels of every sampled 2D input around the same
# relative position, and writes the pixel shader's disassembly (ps.txt). For "this pass makes
# values far brighter than its inputs" (DW8's bloom: 306 from a scene that peaks at 11).
import os
import struct
import renderdoc as rd

capture_path = os.environ["RD_CAPTURE"]
out_dir = os.environ["RD_OUT"]
event = int(os.environ["RD_EVENT"])
os.makedirs(out_dir, exist_ok=True)
log = open(os.path.join(out_dir, "hot.txt"), "w", encoding="utf-8")


def halfs(data, count):
    return struct.unpack("<%de" % count, data[:count * 2])


def texels(controller, tex, x0, y0, w, h):
    """RGBA floats of a w x h block at (x0, y0) of mip 0 (RGBA16F or R32F/RGBA32F)."""
    data = controller.GetTextureData(tex.resourceId, rd.Subresource(0, 0, 0))
    fmt = tex.format.Name()
    rows = []
    for y in range(y0, min(y0 + h, tex.height)):
        row = []
        for x in range(x0, min(x0 + w, tex.width)):
            i = y * tex.width + x
            if "R16G16B16A16" in fmt:
                row.append(halfs(data[i * 8:i * 8 + 8], 4))
            elif "R32G32B32A32" in fmt:
                row.append(struct.unpack("<4f", data[i * 16:i * 16 + 16]))
            elif fmt.startswith("R32_"):
                row.append(struct.unpack("<f", data[i * 4:i * 4 + 4]))
        rows.append(row)
    return rows


def run(controller):
    textures = {t.resourceId: t for t in controller.GetTextures()}
    controller.SetFrameEvent(event, True)
    state = controller.GetPipelineState()
    out_rid = state.GetOutputTargets()[0]
    out_rid = out_rid.resource if hasattr(out_rid, "resource") else out_rid.resourceId
    out = textures[out_rid]
    data = controller.GetTextureData(out_rid, rd.Subresource(0, 0, 0))
    best, best_i = -1.0, 0
    n = out.width * out.height
    for i in range(n):
        r, g, b, a = halfs(data[i * 8:i * 8 + 8], 4)
        v = max(r, g, b)
        if v == v and v > best:  # skips NaN
            best, best_i = v, i
    bx, by = best_i % out.width, best_i // out.width
    log.write("output %dx%d %s: brightest %.3f at (%d, %d): %s\n" % (
        out.width, out.height, out.format.Name(), best, bx, by,
        texels(controller, out, bx, by, 1, 1)[0][0]))
    nans = sum(1 for i in range(0, n, 7) if any(v != v for v in halfs(data[i * 8:i * 8 + 8], 4)))
    log.write("NaN pixels (sampled every 7th): %d\n" % nans)
    for slot, used in enumerate(state.GetReadOnlyResources(rd.ShaderStage.Pixel)):
        desc = used.descriptor if hasattr(used, "descriptor") else None
        if not desc or desc.resource not in textures:
            continue
        t = textures[desc.resource]
        cx, cy = int(bx * t.width / out.width), int(by * t.height / out.height)
        log.write("\ninput %d %dx%d %s around (%d, %d):\n" % (slot, t.width, t.height, t.format.Name(), cx, cy))
        for row in texels(controller, t, max(0, cx - 2), max(0, cy - 2), 6, 6):
            log.write("  " + " | ".join(" ".join("%.3f" % v for v in px) for px in row) + "\n")
    refl = state.GetShaderReflection(rd.ShaderStage.Pixel)
    pipe = state.GetGraphicsPipelineObject()
    targets = controller.GetDisassemblyTargets(True)
    with open(os.path.join(out_dir, "ps.txt"), "w", encoding="utf-8") as f:
        f.write(controller.DisassembleShader(pipe, refl, targets[0]))
    log.write("\npixel shader disassembly (%s) in ps.txt\n" % targets[0])


def load():
    cap = rd.OpenCaptureFile()
    if cap.OpenFile(capture_path, "", None) != rd.ResultCode.Succeeded:
        log.write("cannot open capture\n")
        return
    result, controller = cap.OpenCapture(rd.ReplayOptions(), None)
    if result != rd.ResultCode.Succeeded:
        log.write("cannot replay: %s\n" % str(result))
        return
    try:
        run(controller)
    except Exception as e:
        import traceback
        log.write("error: %s\n%s" % (e, traceback.format_exc()))
    controller.Shutdown()
    cap.Shutdown()


load()
log.close()
os._exit(0)
