# Run inside RenderDoc's UI: qrenderdoc.exe --ui-python rd_draw_images.py
# Env: RD_CAPTURE (the .rdc), RD_OUT (directory). For every draw of the frame: the textures its
# pixel shader reads and its colour outputs, as PNG (d<N>_in<slot>.png, d<N>_out<i>.png), and
# their centre pixel values in draws.txt. Meant for frames with few draws (videos, menus);
# RD_EVENTS=<event ids> limits it to those draws in long frames.
import os
import renderdoc as rd

capture_path = os.environ["RD_CAPTURE"]
out_dir = os.environ["RD_OUT"]
os.makedirs(out_dir, exist_ok=True)
log = open(os.path.join(out_dir, "draws.txt"), "w", encoding="utf-8")


def walk(actions):
    for a in actions:
        if a.children:
            yield from walk(a.children)
        else:
            yield a


def save(controller, resource, path):
    s = rd.TextureSave()
    s.resourceId = resource
    s.destType = rd.FileType.PNG
    s.alpha = rd.AlphaMapping.Preserve
    controller.SaveTexture(s, path)


def centre(controller, textures, resource):
    t = textures.get(resource)
    if not t:
        return "?"
    v = controller.PickPixel(resource, t.width // 2, t.height // 2, rd.Subresource(0, 0, 0), rd.CompType.Typeless)
    return "%dx%d %s centre=(%.3f %.3f %.3f %.3f)" % (t.width, t.height, t.format.Name(),
                                                     v.floatValue[0], v.floatValue[1], v.floatValue[2], v.floatValue[3])


def run(controller):
    textures = {t.resourceId: t for t in controller.GetTextures()}
    draws = [a for a in walk(controller.GetRootActions()) if a.flags & (rd.ActionFlags.Drawcall | rd.ActionFlags.Dispatch)]
    # RD_EVENTS=<id,id,...>: only these draws (by event id), e.g. one pass of a long frame.
    if os.environ.get("RD_EVENTS"):
        wanted = {int(e) for e in os.environ["RD_EVENTS"].split(",")}
        draws = [a for a in draws if a.eventId in wanted]
    log.write("%d draws/dispatches\n" % len(draws))
    for n, a in enumerate(draws):
        controller.SetFrameEvent(a.eventId, True)
        state = controller.GetPipelineState()
        log.write("\n#%d event %d %s\n" % (n, a.eventId, a.GetName(controller.GetStructuredFile())))
        for slot, used in enumerate(state.GetReadOnlyResources(rd.ShaderStage.Pixel)):
            for desc in [used.descriptor] if hasattr(used, "descriptor") else used.resources:
                rid = desc.resource
                if rid == rd.ResourceId.Null() or rid not in textures:
                    continue
                save(controller, rid, os.path.join(out_dir, "d%d_in%d.png" % (n, slot)))
                log.write("  in%d %s\n" % (slot, centre(controller, textures, rid)))
        for i, target in enumerate(state.GetOutputTargets()):
            rid = target.resource if hasattr(target, "resource") else target.resourceId
            if rid == rd.ResourceId.Null():
                continue
            save(controller, rid, os.path.join(out_dir, "d%d_out%d.png" % (n, i)))
            log.write("  out%d %s\n" % (i, centre(controller, textures, rid)))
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
