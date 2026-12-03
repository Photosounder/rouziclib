// only used in spacewar's blit_hrgb_sprite* (game.c)
int sprite_offsets_old(int32_t fbw, int32_t fbh, int32_t spw, int32_t sph, int32_t *pos_x, int32_t *pos_y, int32_t *offset_x, int32_t *offset_y, int32_t *start_x, int32_t *start_y, int32_t *stop_x, int32_t *stop_y, int hmode, int vmode)
{
	if (hmode==A_CEN)	*pos_x -= (spw>>1);
	if (hmode==A_RIG)	*pos_x -= (spw-1);
	if (vmode==A_CEN)	*pos_y -= (sph>>1);
	if (vmode==A_BOT)	*pos_y -= (sph-1);

	*offset_x = *pos_x;
	*offset_y = *pos_y;
	if (*pos_x < 0)		*start_x = -*pos_x;	else	*start_x = 0;
	if (*pos_y < 0)		*start_y = -*pos_y;	else	*start_y = 0;
	if (*pos_x+spw >= fbw)	*stop_x = fbw - *pos_x;	else	*stop_x = spw;
	if (*pos_y+sph >= fbh)	*stop_y = fbh - *pos_y;	else	*stop_y = sph;

	if (*stop_x <= *start_x || *stop_y <= *start_y)
		return 1;					// a return value of 1 means the sprite is off-screen
	return 0;
}

int sprite_offsets(raster_t r, xyi_t *pos, xyi_t *offset, xyi_t *start, xyi_t *stop, int hmode, int vmode)
{
	if (hmode==A_CEN)	pos->x -= (r.dim.x>>1);
	if (hmode==A_RIG)	pos->x -= (r.dim.x-1);
	if (vmode==A_CEN)	pos->y -= (r.dim.y>>1);
	if (vmode==A_BOT)	pos->y -= (r.dim.y-1);

	offset->x = pos->x;
	offset->y = pos->y;
	if (pos->x < 0)			start->x = -pos->x;		else	start->x = 0;
	if (pos->y < 0)			start->y = -pos->y;		else	start->y = 0;
	if (pos->x+r.dim.x >= fb->r.dim.x)	stop->x = fb->r.dim.x - pos->x;	else	stop->x = r.dim.x;
	if (pos->y+r.dim.y >= fb->r.dim.y)	stop->y = fb->r.dim.y - pos->y;	else	stop->y = r.dim.y;

	if (stop->x <= start->x || stop->y <= start->y)
		return 1;					// a return value of 1 means the sprite is off-screen
	return 0;
}

int calc_blit_bounds(xyi_t in_dim, xyi_t out_dim, xyi_t offset, recti_t *bounds)
{
	bounds->p0 = max_xyi(neg_xyi(offset), XYI0);
	bounds->p1 = min_xyi(sub_xyi(out_dim, offset), in_dim);

	if (bounds->p1.x <= bounds->p0.x || bounds->p1.y <= bounds->p0.y)
		return 1;
	return 0;
}

void blit_sprite(raster_t r, xyi_t pos, const blend_func_t bf, int hmode, int vmode)
{
	int32_t iy_r0, iy_r1;
	int32_t ix, iy;
	xyi_t offset, start, stop;

	if (sprite_offsets(r, &pos, &offset, &start, &stop, hmode, vmode))
		return ;

	if (bf==blend_solid && fb->r.transmittance==0)	// if the sprite is opaque then it can be blitted whole lines at a time (its alpha is turned into transmittance otherwise)
	{
		for (iy=start.y; iy<stop.y; iy++)
		{
			iy_r0 = (iy + offset.y) * fb->r.dim.x + offset.x;
			iy_r1 = iy * r.dim.x;
			memcpy(&fb->r.l[iy_r0+start.x], &r.l[iy_r1+start.x], (stop.x-start.x) * sizeof(lrgb_t));
		}
		return;
	}

	for (iy=start.y; iy<stop.y; iy++)
	{
		iy_r0 = (iy + offset.y) * fb->r.dim.x + offset.x;
		iy_r1 = iy * r.dim.x;

		for (ix=start.x; ix<stop.x; ix++)
		{
			bf(&fb->r.l[iy_r0+ix], r.l[iy_r1+ix], 32768);
		}
	}
}

void blit_overlay(raster_t r)
{
	size_t i, wh;
	lrgb_t *p;

	// Current overlay: ONES: 349998   MIDS: 20470   ZEROS: 169436
	// Cycles:	    ONES: 7	   MIDS: 11	 ZEROS: ~0

	wh = mul_x_by_y_xyi(fb->r.dim);
	for (i=0; i < wh; i++)
	{
		p = &r.l[i];

		if (p->a)
		if (p->a==ONE)
			fb->r.l[i] = *p;
		else
		{
			fb->r.l[i].r = (((int32_t) p->r - (int32_t) fb->r.l[i].r) * p->a >> LBD) + fb->r.l[i].r;
			fb->r.l[i].g = (((int32_t) p->g - (int32_t) fb->r.l[i].g) * p->a >> LBD) + fb->r.l[i].g;
			fb->r.l[i].b = (((int32_t) p->b - (int32_t) fb->r.l[i].b) * p->a >> LBD) + fb->r.l[i].b;
		}
	}
}

void blit_scale_nearest(raster_t r, xy_t pos, xy_t ipscale, xyi_t start, xyi_t stop)
{
	int32_t ix, iy, biyw;
	static int32_t lastw=0, *xluti=NULL;

	if (r.l==NULL)
		return ;

	if (lastw <= fb->r.dim.x)		// if the width of the screen has increased
	{
		lastw = fb->r.dim.x;
		if (xluti) free (xluti);
		xluti = calloc (fb->r.dim.x, sizeof(int32_t));	// change the size of xluti
	}

	for (ix=start.x; ix<stop.x; ix++)	// recompute LUT
		xluti[ix] = rangelimit_i32( nearbyint(((double) ix - pos.x) * ipscale.x) , 0, r.dim.x-1);

	for (iy=start.y; iy<stop.y; iy++)
	{
		biyw = rangelimit_i32( nearbyint(((double) iy - pos.y) * ipscale.y) , 0, r.dim.y-1) * r.dim.x;

		for (ix=start.x; ix<stop.x; ix++)
		{
			fb->r.l[iy*fb->r.dim.x + ix] = r.l[biyw + xluti[ix]];
		}
	}
}

static frgb_t blit_read_frgb(const raster_t *r, xyi_t jp, size_t i)
{
	frgb_t pv;

	// The source pixel in floating point, a transmittance channel turned into alpha as the drawing queue reads it
	if (r->buf)
		pv = get_yuv420p_pixel_in_frgb((raster_t *) r, jp);
	else if (r->sq)
		pv = sqrgb_to_frgb(r->sq[i]);
	else if (r->f)
		pv = clamp_frgba(r->f[i]);
	else if (r->srgb)
		pv = rgb8_to_frgb(r->srgb[i], r->rgb8_transfer);
	else
		pv = lrgb_to_frgb(r->l[i]);
	if (r->transmittance)
		pv.a = 1.f - pv.a;
	return pv;
}

static int blit_aanearest_axis(int dst_count, int src_dim, double pscale, double pos, int *j0, float *w0, float *w1)
{
	int ip, in_range = 0;

	// For each destination pixel along one axis, the first source pixel its footprint covers and the weights of that pixel and the
	// next, by how much of the footprint (a source pixel wide divided by the scale, at most 1) each covers, source pixel j spanning
	// j-0.5 to j+0.5. Pixels outside the source weigh nothing
	for (ip=0; ip < dst_count; ip++)
	{
		double pin = (ip - pos) / pscale, u0 = pin - 0.5/pscale + 0.5, u1 = pin + 0.5/pscale + 0.5;
		double edge = floor(u0) + 1.;
		j0[ip] = (int) floor(u0);
		if (u1 <= edge)
		{
			w0[ip] = 1.f;
			w1[ip] = 0.f;
		}
		else
		{
			w0[ip] = (edge - u0) * pscale;
			w1[ip] = 1.f - w0[ip];
		}
		if (j0[ip] < 0 || j0[ip] >= src_dim)
			w0[ip] = 0.f;
		if (j0[ip]+1 < 0 || j0[ip]+1 >= src_dim)
			w1[ip] = 0.f;
		in_range |= w0[ip] > 0.f || w1[ip] > 0.f;
	}
	return in_range;
}

static int blit_near_whole(double v)
{
	// Within a millionth of a whole number, as positions and scales that are whole on screen come back from world coordinates
	return fabs(v - nearbyint(v)) < 1e-6;
}

static void blit_scale_aanearest(raster_t r, xy_t pscale, xy_t pos, int float_output)
{
	xyi_t ip, start, stop;
	int ix, iy;
	frgb_t sum;

	// Whole positions and scales snapped to them, so that a blit that's whole on screen takes each pixel whole
	if (blit_near_whole(pos.x) && blit_near_whole(pos.y))
		pos = xy(nearbyint(pos.x), nearbyint(pos.y));
	if (blit_near_whole(pscale.x) && blit_near_whole(pscale.y))
		pscale = xy(nearbyint(pscale.x), nearbyint(pscale.y));

	// The destination rectangle the source can cover, then each axis's source pixels and weights once for the whole blit
	start = max_xyi(XYI0, xy_to_xyi(floor_xy(sub_xy(pos, mul_xy(pscale, set_xy(0.5))))));
	stop = min_xyi(fb->r.dim, add_xyi(XYI1, xy_to_xyi(ceil_xy(add_xy(pos, mul_xy(pscale, xy(r.dim.x - 0.5, r.dim.y - 0.5)))))));
	if (stop.x <= start.x || stop.y <= start.y)
		return;
	int nx = stop.x - start.x, ny = stop.y - start.y;
	int lrgb_only = !float_output && r.l && !r.buf && !r.sq && !r.f && !r.srgb;

	// A linear raster at 1:1 on whole pixels onto a linear framebuffer, row by row: each channel is added and capped at ONE, which is
	// what the general loop below comes to exactly, in a loop the compiler can vectorise
	if (lrgb_only && pscale.x == 1. && pscale.y == 1. && pos.x == floor(pos.x) && pos.y == floor(pos.y))
	{
		int ox = (int) pos.x, oy = (int) pos.y;
		int x0 = MAXN(0, ox), x1 = MINN(fb->r.dim.x, ox + r.dim.x), y0 = MAXN(0, oy), y1 = MINN(fb->r.dim.y, oy + r.dim.y);
		for (int y=y0; y < y1; y++)
		{
			uint16_t *d = (uint16_t *) &fb->r.l[(size_t) y * fb->r.dim.x + x0];
			const uint16_t *sp = (const uint16_t *) &r.l[(size_t) (y - oy) * r.dim.x + (x0 - ox)];
			int n = (x1 - x0) * 4;
			if (r.transmittance)
				for (int i=0; i < n; i++)
				{
					uint32_t v = (uint32_t) d[i] + ((i & 3) == 3 ? ONE - sp[i] : sp[i]);
					d[i] = v > ONE ? ONE : v;
				}
			else
				for (int i=0; i < n; i++)
				{
					uint32_t v = (uint32_t) d[i] + sp[i];
					d[i] = v > ONE ? ONE : v;
				}
		}
		return;
	}
	int *jx = calloc(nx, sizeof(int)), *jy = calloc(ny, sizeof(int));
	float *wx = calloc(nx * 2, sizeof(float)), *wy = calloc(ny * 2, sizeof(float));
	if (jx && jy && wx && wy && blit_aanearest_axis(nx, r.dim.x, pscale.x, pos.x - start.x, jx, wx, &wx[nx]) &&
		blit_aanearest_axis(ny, r.dim.y, pscale.y, pos.y - start.y, jy, wy, &wy[ny]))
	{
		for (iy=0; iy < ny; iy++)
		{
			ip.y = start.y + iy;
			if (wy[iy] == 0.f && wy[ny+iy] == 0.f)
				continue;
			for (ix=0; ix < nx; ix++)
			{
				ip.x = start.x + ix;
				if (wx[ix] == 0.f && wx[nx+ix] == 0.f)
					continue;
				size_t id = (size_t) ip.y * fb->r.dim.x + ip.x;

				// One whole linear pixel onto a linear framebuffer (always at 1:1 on whole pixels): added in integers, which is
				// what the floating-point sum below comes to exactly (min(dst + src, ONE) per channel)
				if (lrgb_only && wx[ix] == 1.f && wy[iy] == 1.f)
				{
					lrgb_t d = fb->r.l[id], sp = r.l[(size_t) jy[iy] * r.dim.x + jx[ix]];
					if (r.transmittance)
						sp.a = ONE - sp.a;
					d.r = MINN((uint32_t) d.r + sp.r, ONE);
					d.g = MINN((uint32_t) d.g + sp.g, ONE);
					d.b = MINN((uint32_t) d.b + sp.b, ONE);
					d.a = MINN((uint32_t) d.a + sp.a, ONE);
					fb->r.l[id] = d;
					continue;
				}

				// Added to the framebuffer's pixel as the filtered blit does: one source pixel when the footprint lies inside it
				// (always at 1:1 on whole pixels), otherwise up to four weighted by how much of the footprint they cover
				sum = float_output ? fb->r.f[id] : lrgb_to_frgb(fb->r.l[id]);
				for (int ky=0; ky < 2; ky++)
				{
					float w_y = wy[ky*ny + iy];
					if (w_y == 0.f)
						continue;
					for (int kx=0; kx < 2; kx++)
					{
						float w = w_y * wx[kx*nx + ix];
						if (w == 0.f)
							continue;
						xyi_t jp = xyi(jx[ix] + kx, jy[iy] + ky);
						frgb_t pv = blit_read_frgb(&r, jp, (size_t) jp.y * r.dim.x + jp.x);
						sum = w == 1.f ? add_frgba(sum, pv) : add_frgba(sum, mul_scalar_frgba(pv, w));
					}
				}
				if (float_output)
					fb->r.f[id] = sum;
				else
					fb->r.l[id] = frgb_to_lrgb(sum);
			}
		}
	}
	free(jx);
	free(jy);
	free(wx);
	free(wy);
}

static void blit_scale_linear(raster_t r, xy_t pscale, xy_t pos, int interp, int float_output)
{
	int i, ic;
	float *dst_p, *src_p, sumf[4];
	frgb_t pv;
	double interp_weight;
	flattop_param_t param={0}, *p = &param;

	// Reject generic buffers that this LRGB blitter cannot sample
	if (r.buf && buf_fmt_is_yuv420p(r.buf_fmt)==0)
		return;

	// Stop when no supported source representation is present
	if (r.l==NULL && r.sq==NULL && r.f==NULL && r.srgb==NULL && r.buf==NULL)
		return;

	// Antialiased nearest-neighbour when asked at scales of 1 and above, as the drawing queue does, and at 1:1 on whole pixels,
	// where the flat-top filter only reads the one pixel under each, which is the same
	if ((interp == AA_NEAREST_INTERP && pscale.x >= 1. - 1e-6 && pscale.y >= 1. - 1e-6) ||
		(fabs(pscale.x - 1.) < 1e-6 && fabs(pscale.y - 1.) < 1e-6 && blit_near_whole(pos.x) && blit_near_whole(pos.y)))
	{
		blit_scale_aanearest(r, pscale, pos, float_output);
		return;
	}

	param = flattop_init_param(fb->r.dim, r.dim, pscale, pos);

	for (p->ip.y = p->start.y; p->ip.y < p->stop.y; p->ip.y++)
	{
		for (p->ip.x = p->start.x; p->ip.x < p->stop.x; p->ip.x++)
		{
			flattop_calc_j_bounds(p, pos);

			// Start from the framebuffer's pixel value
			*((frgb_t *)(&sumf)) = float_output ? fb->r.f[p->ip.y*fb->r.dim.x + p->ip.x] : lrgb_to_frgb(fb->r.l[p->ip.y*fb->r.dim.x + p->ip.x]);

			// Calculate pixel value to add
			for (p->jp.y = p->jstart.y; p->jp.y < p->jstop.y; p->jp.y++)
			{
				flattop_calc_weight_y(p);

				for (p->jp.x = p->jstart.x; p->jp.x < p->jstop.x; p->jp.x++)
				{
					i = p->jp.y * r.dim.x + p->jp.x;
					interp_weight = flattop_calc_weight(p);

					// Read and convert input pixel
					pv = blit_read_frgb(&r, p->jp, i);

					// Multiply pixel value by interpolation weight and add to sum
					*((frgb_t *)(&sumf)) = add_frgba(*((frgb_t *)(&sumf)), mul_scalar_frgba(pv, interp_weight));
				}
			}

			// Write pixel to destination
			if (float_output)
				fb->r.f[p->ip.y*fb->r.dim.x + p->ip.x] = *((frgb_t *)(&sumf));
			else
				fb->r.l[p->ip.y*fb->r.dim.x + p->ip.x] = frgb_to_lrgb(*((frgb_t *)(&sumf)));
		}
	}
}

void blit_scale_lrgb(raster_t r, xy_t pscale, xy_t pos, int interp)
{
	// Accumulate decoded samples into the fixed-point framebuffer
	blit_scale_linear(r, pscale, pos, interp, 0);
}

void blit_scale_frgb(raster_t r, xy_t pscale, xy_t pos, int interp)
{
	// Decode byte RGB at sampling time without allocating an intermediate image
	if (r.srgb && r.f==NULL && fb->r.f)
	{
		blit_scale_linear(r, pscale, pos, interp, 1);
		return;
	}

	if (r.f==NULL || fb->r.f==NULL)
		return ;

	blit_scale_float(fb->r.f, fb->r.dim, r.f, r.dim, 4, pscale, pos, get_pixel_address_contig);
}

static int blit_dq_fmt(raster_t *r)
{
	// The format number the drawing queue reads the raster's pixels with
	if (r->buf)
		return r->buf_fmt;
	if (r->sq)
		return 1;

	// With alpha_premul lrgb and srgb rasters are read with their alpha channel, the colours being premultiplied by it, or their
	// transmittance channel (transmittance), turned into alpha
	int t = r->transmittance ? 16 : 0;
	if (r->srgb)
	{
		if (r->rgb8_transfer == RGB8_TRANSFER_GAMMA22)
			return r->alpha_premul ? 7 + t : 4;
		return r->alpha_premul ? 6 + t : 2;
	}
	if (r->l)
		return r->alpha_premul ? 5 + t : 3;
	return 0;
}

void blit_scale_dq(raster_t *r, xy_t pscale, xy_t pos, int interp)
{
#ifndef RL_FREESTANDING
	int ix, iy;
	int32_t *di;
	float *df;
	uint64_t dqbuf_da;
	xy_t rad;
	recti_t bbi;
	int flattop=0, aa_nearest=0;

	if (r->f==NULL && r->sq==NULL && r->srgb==NULL && r->buf==NULL && r->l==NULL)
		return ;

	//if (pscale.x < 1. || pscale.y < 1.)
		flattop = 1;

	if (interp==AA_NEAREST_INTERP && pscale.x >= 1. && pscale.y >= 1.)
	{
		flattop = 0;
		aa_nearest = 1;
	}

	if (aa_nearest)
		rad = add_xy(max_xy(set_xy(0.5), pscale), XY1);
	else
		rad = max_xy(set_xy(1.), pscale);	// for interp == LINEAR_INTERP where the radius is 1 * pscale

	if (drawq_get_bounding_box(make_rect_off(pos, mul_xy( xyi_to_xy(sub_xyi(r->dim, xyi(1, 1))) , pscale ), XY0), rad, &bbi)==0)
		return ;

	dqbuf_da = cl_add_raster_to_data_table(r);

	// Store the drawing parameters in the main drawing queue
	di = drawq_add_to_main_queue(flattop ? DQT_BLIT_FLATTOP : (aa_nearest ? DQT_BLIT_AANEAREST : DQT_BLIT_BILINEAR));
	df = (float *) di;
	di[0] = dqbuf_da;
	di[1] = dqbuf_da >> 32;
	di[2] = r->dim.x;
	di[3] = r->dim.y;
	df[4] = 1./pscale.x;
	df[5] = 1./pscale.y;
	df[6] = -pos.x;
	df[7] = -pos.y;
	di[8] = blit_dq_fmt(r);

	// Initialize byte conversion tables before software workers consume the queue
	if (r->srgb)
		rgb8_to_frgb((srgb_t){0}, r->rgb8_transfer);

	if (flattop)
	{
		pscale = min_xy(pscale, set_xy(1.));
		df[9] = calc_flattop_slope(1./pscale.x);
		df[10] = calc_flattop_slope(1./pscale.y);
	}

	// Go through the affected sectors
	for (iy=bbi.p0.y; iy<=bbi.p1.y; iy++)
		for (ix=bbi.p0.x; ix<=bbi.p1.x; ix++)
			drawq_add_sector_id(iy*fb->sector_w + ix);	// add sector reference
#endif	// RL_FREESTANDING
}

void blit_scale(raster_t *r, xy_t pscale, xy_t pos, int interp)
{
	if (fb->discard)
		return;

	if (fb->use_drawq)
		blit_scale_dq(r, pscale, pos, interp);
	else if (fb->r.use_frgb==0)
		blit_scale_lrgb(*r, pscale, pos, interp);
	else
		blit_scale_frgb(*r, pscale, pos, interp);
}

void blit_scale_rotated_dq(raster_t *r, xy_t pscale, xy_t pos, double angle, xy_t rot_centre, int interp)
{
#ifndef RL_FREESTANDING
	int i, ix, iy;
	int32_t *di;
	float *df;
	uint64_t dqbuf_da;
	xy_t rad;
	recti_t bbi;
	double costh=1., sinth=0.;
	rect_t obr, rbr;
	xy_t rp[4];
	int aa_nearest=0;

	if (r->f==NULL && r->sq==NULL && r->srgb==NULL && r->buf==NULL && r->l==NULL)
		return ;

	if (interp==AA_NEAREST_INTERP && pscale.x >= 1. && pscale.y >= 1.)
		aa_nearest = 1;

	if (aa_nearest)
		rad = add_xy(max_xy(set_xy(0.5), pscale), XY1);
	else
		rad = max_xy(set_xy(1.), pscale);	// for interp == LINEAR_INTERP where the radius is 1 * pscale

	costh = cos(angle);
	sinth = sin(angle);

	// pos originally is the screen position of the first pixel if angle was 0
	// we must turn it into the screen position after rotation around rot_centre
	obr = rect_add_margin(make_rect_off(pos, mul_xy( xyi_to_xy(sub_xyi(r->dim, xyi(1, 1))) , pscale ), XY0), rad);		// original bounding rectangle
	pos = rotate_xy2_pre_around_point(pos, rot_centre, costh, sinth);
	rp[0] = rotate_xy2_pre_around_point(obr.p0, rot_centre, costh, sinth);
	rp[1] = rotate_xy2_pre_around_point(rect_p01(obr), rot_centre, costh, sinth);
	rp[2] = rotate_xy2_pre_around_point(rect_p10(obr), rot_centre, costh, sinth);
	rp[3] = rotate_xy2_pre_around_point(obr.p1, rot_centre, costh, sinth);
	rbr.p0 = rp[0];
	rbr.p1 = rp[0];
	for (i=1; i < 4; i++)		// rbr is a bounding rectangle that contains the rotated rectangle
	{
		rbr.p0 = min_xy(rbr.p0, rp[i]);
		rbr.p1 = max_xy(rbr.p1, rp[i]);
	}

	if (drawq_get_bounding_box(rbr, rad, &bbi)==0)
		return ;

	dqbuf_da = cl_add_raster_to_data_table(r);

	// store the drawing parameters in the main drawing queue
	di = drawq_add_to_main_queue(aa_nearest ? DQT_BLIT_AANEAREST_ROT : DQT_BLIT_FLATTOP_ROT);
	df = (float *) di;
	di[0] = dqbuf_da;
	di[1] = dqbuf_da >> 32;
	di[2] = r->dim.x;
	di[3] = r->dim.y;
	df[4] = 1./pscale.x;
	df[5] = -pos.x;
	df[6] = -pos.y;
	di[7] = blit_dq_fmt(r);

	// Initialize byte conversion tables before software workers consume the queue
	if (r->srgb)
		rgb8_to_frgb((srgb_t){0}, r->rgb8_transfer);

	if (aa_nearest)
	{
		df[8] = costh;
		df[9] = -sinth;
	}
	else
	{
		pscale = min_xy(pscale, set_xy(1.));
		df[8] = calc_flattop_slope(1./pscale.x);
		df[9] = costh;
		df[10] = -sinth;
	}

	// go through the affected sectors
	for (iy=bbi.p0.y; iy<=bbi.p1.y; iy++)
		for (ix=bbi.p0.x; ix<=bbi.p1.x; ix++)
			drawq_add_sector_id(iy*fb->sector_w + ix);	// add sector reference
#endif	// RL_FREESTANDING
}

void blit_scale_rotated(raster_t *r, xy_t pscale, xy_t pos, double angle, xy_t rot_centre, int interp)
{
	if (fb->discard)
		return;

	if (angle==0.)
	{
		blit_scale(r, pscale, pos, interp);
		return ;
	}

	if (fb->use_drawq)
		blit_scale_rotated_dq(r, pscale, pos, angle, rot_centre, interp);
}

rect_t blit_in_rect_off_rotated(raster_t *raster, rect_t r, xy_t off, int keep_aspect_ratio, double angle, xy_t rot_centre, int interp)
{
	xy_t pscale, pos;
	rect_t image_frame;

	// Make the image frame to fit the image into
	if (keep_aspect_ratio)
	{
		image_frame = fit_rect_in_area( xyi_to_xy(raster->dim), r, off );

		// Rectify the order of the coordinates if necessary
		if (r.p0.x > r.p1.x)
			swap_double(&image_frame.p0.x, &image_frame.p1.x);
		if (r.p0.y > r.p1.y)
			swap_double(&image_frame.p0.y, &image_frame.p1.y);
	}
	else
		image_frame = r;

	// Calculate scale and offset
	rect_range_and_dim_to_scale_offset(image_frame, raster->dim, &pscale, &pos, 0);

	// Blit
	blit_scale_rotated(raster, pscale, pos, angle, rot_centre, interp);

	return wc_rect(image_frame);
}

rect_t blit_in_rect_rotated(raster_t *raster, rect_t r, int keep_aspect_ratio, double angle, xy_t rot_centre, int interp)
{
	return blit_in_rect_off_rotated(raster, r, xy(0.5, 0.5), keep_aspect_ratio, angle, rot_centre, interp);
}
