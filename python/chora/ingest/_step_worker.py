"""Runs in a separate process: argv = source, target, tolerance (m), angle (rad), kernel version."""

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
        from OCP.IFSelect import IFSelect_RetDone
        from OCP.STEPControl import STEPControl_Reader
        from OCP.TopAbs import TopAbs_FACE, TopAbs_REVERSED, TopAbs_SOLID
        from OCP.TopExp import TopExp_Explorer
        from OCP.TopLoc import TopLoc_Location
        from OCP.TopoDS import TopoDS

        # The build without VTK has another name and the same kernel.
        names = ("cadquery-ocp", "cadquery-ocp-novtk")
        if version not in [d.version for d in distributions() if d.metadata["Name"] in names]:
            return 3
    except ImportError:
        return 3

    reader = STEPControl_Reader()
    if reader.ReadFile(source) != IFSelect_RetDone or not reader.TransferRoots():
        return 2
    shape = reader.OneShape()  # the reader converts the file's unit to millimetres
    if shape.IsNull() or not TopExp_Explorer(shape, TopAbs_SOLID).More():
        return 2
    BRepMesh_IncrementalMesh(shape, tolerance * 1000.0, False, angle, False)  # one thread: fixed order
    vertices, triangles = [], []
    faces = TopExp_Explorer(shape, TopAbs_FACE)
    while faces.More():
        face = TopoDS.Face(faces.Current()) if hasattr(TopoDS, "Face") else TopoDS.Face_s(faces.Current())
        where = TopLoc_Location()
        mesh = BRep_Tool.Triangulation_s(face, where)
        if mesh is None:
            return 2
        move, base = where.Transformation(), len(vertices)
        for i in range(1, mesh.NbNodes() + 1):
            p = mesh.Node(i).Transformed(move)
            vertices.append((p.X() / 1000.0, p.Y() / 1000.0, p.Z() / 1000.0))
        for i in range(1, mesh.NbTriangles() + 1):
            a, b, c = mesh.Triangle(i).Get()
            if face.Orientation() == TopAbs_REVERSED:
                b, c = c, b
            triangles.append((base + a - 1, base + b - 1, base + c - 1))
        faces.Next()
    if not triangles:
        return 2
    np.savez(target, v=np.array(vertices, np.float64), t=np.array(triangles, np.uint32))
    return 0


if __name__ == "__main__":
    sys.exit(main())
