# Run inside RenderDoc's UI: qrenderdoc.exe --ui-python rd_passes.py
# Env: RD_CAPTURE (the .rdc), RD_OUT (directory). The frame as a list of passes: consecutive
# draws/dispatches that write the same colour targets form one pass. For each pass: its draw
# range, targets (size, format) and the textures its last draw samples; the last draw's colour
# output is saved as p<N>_out<i>.png with its average and centre values in passes.txt.
# For long frames (thousands of draws) where per-draw dumps are too much.
import os
import renderdoc as rd

capture_path = os.environ["RD_CAPTURE"]
out_dir = os.environ["RD_OUT"]
os.makedirs(out_dir, exist_ok=True)
log = open(os.path.join(out_dir, "passes.txt"), "w", encoding="utf-8")


def walk(actions):
    for a in actions:
        if a.children:
            yield from walk(a.children)
        else:
            yield a


def run(controller):
    textures = {t.resourceId: t for t in controller.GetTextures()}
    actions = [a for a in walk(controller.GetRootActions())
               if a.flags & (rd.ActionFlags.Drawcall | rd.ActionFlags.Dispatch)]
    log.write("%d draws/dispatches\n" % len(actions))

    def describe(rid):
        t = textures.get(rid)
        return "%dx%d %s" % (t.width, t.height, t.format.Name()) if t else str(rid)

    passes = []
    for a in actions:
        targets = tuple(o for o in a.outputs if o != rd.ResourceId.Null())
        kind = "dispatch" if a.flags & rd.ActionFlags.Dispatch else "draw"
        if passes and passes[-1]["targets"] == targets and passes[-1]["kind"] == kind:
            passes[-1]["last"] = a
            passes[-1]["count"] += 1
        else:
            passes.append(dict(targets=targets, kind=kind, first=a, last=a, count=1))
    log.write("%d passes\n" % len(passes))
    for n, p in enumerate(passes):
        a = p["last"]
        controller.SetFrameEvent(a.eventId, True)
        state = controller.GetPipelineState()
        log.write("\n#%d %s x%d events %d-%d\n" % (n, p["kind"], p["count"], p["first"].eventId, a.eventId))
        for slot, used in enumerate(state.GetReadOnlyResources(rd.ShaderStage.Pixel if p["kind"] == "draw" else rd.ShaderStage.Compute)):
            desc = used.descriptor if hasattr(used, "descriptor") else None
            if desc and desc.resource != rd.ResourceId.Null() and desc.resource in textures:
                log.write("  samples %s\n" % describe(desc.resource))
        for i, rid in enumerate(p["targets"]):
            t = textures.get(rid)
            if not t:
                continue
            path = os.path.join(out_dir, "p%03d_out%d.png" % (n, i))
            s = rd.TextureSave()
            s.resourceId = rid
            s.destType = rd.FileType.PNG
            s.alpha = rd.AlphaMapping.Discard
            controller.SaveTexture(s, path)
            v = controller.PickPixel(rid, t.width // 2, t.height // 2, rd.Subresource(0, 0, 0), rd.CompType.Typeless)
            mn, mx = controller.GetMinMax(rid, rd.Subresource(0, 0, 0), rd.CompType.Typeless)
            log.write("  out%d %s centre=(%.3f %.3f %.3f %.3f) max=(%.3f %.3f %.3f)\n" % (
                i, describe(rid), v.floatValue[0], v.floatValue[1], v.floatValue[2], v.floatValue[3],
                mx.floatValue[0], mx.floatValue[1], mx.floatValue[2]))
        log.flush()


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
