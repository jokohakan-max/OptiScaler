"""CPU geometry validation only; no GPU or compiled-shader equivalence claim."""
import unittest
import random

def remap(x,y,gx,gy):
    linear=y*gx+x
    stripe=linear//(8*gy)
    width=min(8,gx-8*stripe)
    offset=linear-stripe*8*gy
    return stripe*8+offset%width,offset//width

class TuringTests(unittest.TestCase):
    def test_remap(self):
        for gx in [1,2,7,8,9,15,16,17,31,32,33,120,160]:
            for gy in [1,2,7,68,135,180]:
                mapped={remap(x,y,gx,gy) for y in range(gy) for x in range(gx)}
                self.assertEqual(mapped,{(x,y) for y in range(gy) for x in range(gx)})
    def test_partial_groups_and_halo(self):
        rng=random.Random(29)
        for w,h in [(1,1),(7,5),(16,8),(17,9),(31,19),(1920,1080),(2560,1440),(1921,1081)]:
            for tx,ty in [(8,8),(16,8),(32,4)]:
                gx=(w+tx-1)//tx
                gy=(h+ty-1)//ty
                for n in range(120):
                    x,y=rng.randrange(w),rng.randrange(h)
                    px,py=x//tx,y//ty
                    lx,ly=x%tx,y%ty
                    for dx,dy in [(0,0),(-1,0),(1,0),(0,-1),(0,1)]:
                        expected=(max(0,min(w-1,x+dx)),max(0,min(h-1,y+dy)))
                        qx,qy=lx+1+dx,ly+1+dy
                        self.assertTrue(0<=qx<tx+2 and 0<=qy<ty+2)
                        actual=(max(0,min(w-1,px*tx+qx-1)),max(0,min(h-1,py*ty+qy-1)))
                        self.assertEqual(actual,expected)
                # All locations, including the halo, written exactly once by cooperative loading.
                slots=(tx+2)*(ty+2)
                observed=[i for lane in range(tx*ty) for i in range(lane,slots,tx*ty)]
                self.assertEqual(sorted(observed),list(range(slots)))
                self.assertGreaterEqual(gx*tx,w)
                self.assertGreaterEqual(gy*ty,h)

if __name__=='__main__':
    unittest.main()
