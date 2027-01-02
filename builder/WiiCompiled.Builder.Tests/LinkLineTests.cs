using Xunit;

namespace WiiCompiled.Builder.Tests;

public sealed class LinkLineTests : IDisposable
{
    private readonly TestFiles _files = new();

    public void Dispose() => _files.Dispose();

    private static LinkFiles Parts(string? runtime) =>
        new("/sdk", "/sdk/lib/v3", ["/work/code/b.o", "/work/game/a.o"], runtime, "/out/Game", "/out/Game.pdb", "/work/link.map");

    [Fact]
    public void Placeholders_are_filled_and_objects_are_sorted()
    {
        string[] template = ["-o", "{out}", "{objects}", "{cpu}/lib.a", "{game-runtime}", "--pdb={pdb}", "-Map={map}", "{sdk}/x"];
        Assert.Equal(["-o", "/out/Game", "/work/game/a.o", "/work/code/b.o", "/sdk/lib/v3/lib.a", "/games/lib.a", "--pdb=/out/Game.pdb", "-Map=/work/link.map", "/sdk/x"],
            LinkLine.Expand(template, Parts("/games/lib.a")));
        Assert.Equal(["/work/game/a.o", "/work/code/b.o"], LinkLine.Expand(["{objects}", "{game-runtime}"], Parts(null)));
    }

    [Fact]
    public void An_archive_option_goes_together_with_the_archive()
    {
        string[] template = ["-force_load", "{cpu}/lib.a", "-force_load", "{game-runtime}", "-o", "{out}"];
        Assert.Equal(["-force_load", "/sdk/lib/v3/lib.a", "-force_load", "/games/lib.a", "-o", "/out/Game"], LinkLine.Expand(template, Parts("/games/lib.a")));
        Assert.Equal(["-force_load", "/sdk/lib/v3/lib.a", "-o", "/out/Game"], LinkLine.Expand(template, Parts(null)));
    }

    [Theory]
    [InlineData("""{"schema":1,"arguments":["{out}","{objects}"]}""")]
    [InlineData("""{"schema":1,"arguments":["{out}","{objects}","{objects}","{game-runtime}"]}""")]
    [InlineData("""{"schema":1,"arguments":["{objects}","{game-runtime}"]}""")]
    [InlineData("""{"schema":2,"arguments":["{out}","{objects}","{game-runtime}"]}""")]
    [InlineData("""{"schema":1,"arguments":["{out}","{objects}","{game-runtime}",null]}""")]
    [InlineData("""{"schema":1}""")]
    [InlineData("nothing")]
    public void A_template_without_all_parts_is_refused(string text) => Assert.Equal(BuildError.SdkDamaged,
        Assert.Throws<BuildException>(() => LinkLine.Read(_files.Write("link.json", text))).Error);

    [Fact]
    public void Response_files_quote_every_argument()
    {
        var path = Path.Combine(_files.Root, "link.rsp");
        LinkLine.WriteResponse(path, ["-o", "/a folder/it", "say \"hi\"", "back\\slash"]);
        var slash = OperatingSystem.IsWindows() ? "back\\slash" : "back\\\\slash";
        Assert.Equal(["\"-o\"", "\"/a folder/it\"", "\"say \\\"hi\\\"\"", $"\"{slash}\""], File.ReadAllLines(path));
    }
}
