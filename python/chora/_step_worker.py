"""Runs in a separate process: argv = source, target, tolerance (mm), angle (rad), kernel version.

Writes one closed mesh for each solid, in metres, under the path of its names in the assembly."""

import sys


def main() -> int:
    source, target, tolerance, angle, version = sys.argv[1], sys.argv[2], float(sys.argv[3]), float(sys.argv[4]), sys.argv[5]
    try:
        import resource

        resource.setrlimit(resource.RLIMIT_AS, (6 << 30, 6 << 30))
        resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    except (ImportError, ValueError, OSError):
        pass
    try:
        from importlib.metadata import distributions

        import numpy as np
        from OCP.BRep import BRep_Tool
        from OCP.BRepMesh import BRepMesh_IncrementalMesh
        from OCP.collections import Sequence_TDF_Label
        from OCP.IFSelect import IFSelect_RetDone
        from OCP.STEPCAFControl import STEPCAFControl_Reader
        from OCP.TCollection import TCollection_ExtendedString
        from OCP.TDataStd import TDataStd_Name
        from OCP.TDF import TDF_Label
        from OCP.TDocStd import TDocStd_Document
        from OCP.TopAbs import TopAbs_FACE, TopAbs_REVERSED, TopAbs_SOLID
        from OCP.TopExp import TopExp_Explorer
        from OCP.TopLoc import TopLoc_Location
        from OCP.TopoDS import TopoDS
        from OCP.XCAFDoc import XCAFDoc_DocumentTool, XCAFDoc_ShapeTool

        names = ("cadquery-ocp", "cadquery-ocp-novtk")  # the build without VTK has the same kernel
        if version not in [d.version for d in distributions() if d.metadata["Name"] in names]:
            return 3
    except ImportError:
        return 3

    document = TDocStd_Document(TCollection_ExtendedString("board"))
    reader = STEPCAFControl_Reader()
    reader.SetNameMode(True)
    if reader.ReadFile(source) != IFSelect_RetDone or not reader.Transfer(document):  # converts to millimetres
        return 2
    tool = XCAFDoc_DocumentTool.ShapeTool_s(document.Main())
    as_face = getattr(TopoDS, "Face_s", None) or TopoDS.Face
    found, arrays = [], {}

    def name_of(label):
        name = TDataStd_Name()
        return name.Get().ToExtString() if label.FindAttribute(TDataStd_Name.GetID_s(), name) else ""

    def mesh(path, shape):
        solids = TopExp_Explorer(shape, TopAbs_SOLID)
        while solids.More():
            solid = solids.Current()
            BRepMesh_IncrementalMesh(solid, tolerance, False, angle, False)  # one thread: fixed order
            corners, triangles = [], []
            faces = TopExp_Explorer(solid, TopAbs_FACE)
            while faces.More():
                face, where = as_face(faces.Current()), TopLoc_Location()
                part = BRep_Tool.Triangulation_s(face, where)
                if part is None:
                    raise ValueError("a face has no mesh")
                move, base = where.Transformation(), len(corners)
                for i in range(1, part.NbNodes() + 1):
                    p = part.Node(i).Transformed(move)
                    corners.append((p.X() / 1000.0, p.Y() / 1000.0, p.Z() / 1000.0))
                for i in range(1, part.NbTriangles() + 1):
                    a, b, c = part.Triangle(i).Get()
                    if face.Orientation() == TopAbs_REVERSED:
                        b, c = c, b
                    triangles.append((base + a - 1, base + b - 1, base + c - 1))
                faces.Next()
            if triangles:
                arrays[f"v{len(found)}"], arrays[f"t{len(found)}"] = np.array(corners, np.float64), np.array(triangles, np.uint32)
                found.append("/".join(path))
            solids.Next()

    def walk(label, path, place, depth):
        if depth > 32 or len(found) > 10000:
            raise ValueError("the assembly is too deep or too large")
        real = TDF_Label()
        target_label = real if XCAFDoc_ShapeTool.GetReferredShape_s(label, real) else label
        if XCAFDoc_ShapeTool.IsAssembly_s(target_label):
            children = Sequence_TDF_Label()
            XCAFDoc_ShapeTool.GetComponents_s(target_label, children, False)
            for i in range(1, children.Length() + 1):
                child = children.Value(i)
                walk(child, [*path, name_of(child)], place.Multiplied(XCAFDoc_ShapeTool.GetLocation_s(child)), depth + 1)
        else:
            mesh(path or [name_of(label)], XCAFDoc_ShapeTool.GetShape_s(target_label).Moved(place))

    roots = Sequence_TDF_Label()
    tool.GetFreeShapes(roots)
    try:
        for i in range(1, roots.Length() + 1):
            walk(roots.Value(i), [], TopLoc_Location(), 0)
    except ValueError:
        return 2
    if not found:
        return 2
    np.savez(target, names=np.array(found, dtype=str), **arrays)
    return 0


if __name__ == "__main__":
    sys.exit(main())
