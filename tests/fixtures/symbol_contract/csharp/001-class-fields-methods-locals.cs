// C# defaults: a top-level class without a modifier is internal; a member
// without a modifier is private. Neither is exported (public API).
// @expect sym Box class parent=- vis=internal
// @expect members Box methods=3 fields=2
class Box
{
    // @expect sym alpha field parent=Box vis=private
    int alpha;
    // @expect sym beta field parent=Box vis=private
    int beta;

    // @expect sym one method parent=Box vis=private params=1
    // @expect sym tmp1 variable parent=one
    int one(int p)
    {
        int tmp1 = p;
        return tmp1;
    }

    // @expect sym two method parent=Box vis=private params=1
    // @expect sym tmp2 variable parent=two
    int two(int p)
    {
        int tmp2 = p;
        return tmp2;
    }

    // @expect sym three method parent=Box vis=private params=1
    // @expect sym tmp3 variable parent=three
    int three(int p)
    {
        int tmp3 = p;
        return tmp3;
    }
}
