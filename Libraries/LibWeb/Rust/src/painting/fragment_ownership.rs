/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

use crate::fast_hash::FastMap;
use crate::layout::LayoutNodeArena;
use crate::layout::inline_content::InlineItem;
use crate::layout::node_data::NodeSlotId;
use crate::painting::node_painting;
use crate::painting::paint_read::{PaintRead, PaintRow};
use crate::painting::paintable_rows::PaintableRowsWrite;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct FragmentRange {
    pub begin: u32,
    pub end: u32,
}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct FragmentOwnershipFilter {
    pub include_everything: bool,
    /// Sorted by begin and disjoint.
    pub included: Vec<FragmentRange>,
    pub excluded: Vec<FragmentRange>,
    /// Indices into `InlineContent::items` owned by this paintable, precomputed in a single pass
    /// per line root so painting many self-painting inline boxes does not scan `content.items` O(n^2).
    pub owned_items: Option<Vec<u32>>,
}

impl FragmentOwnershipFilter {
    pub fn everything() -> Self {
        Self {
            include_everything: true,
            included: Vec::new(),
            excluded: Vec::new(),
            owned_items: None,
        }
    }

    pub(crate) fn owns_fragment(&self, index: u32) -> bool {
        let contains = |ranges: &[FragmentRange]| {
            let end = ranges.partition_point(|range| range.begin <= index);
            end > 0 && index < ranges[end - 1].end
        };
        (self.include_everything || contains(&self.included)) && !contains(&self.excluded)
    }

    pub fn for_each_owned_fragment_index(&self, fragment_count: usize, mut callback: impl FnMut(usize)) {
        let mut excluded_cursor = 0;
        let mut is_excluded = |index: usize| {
            while excluded_cursor < self.excluded.len() && (self.excluded[excluded_cursor].end as usize) <= index {
                excluded_cursor += 1;
            }
            excluded_cursor < self.excluded.len() && index >= self.excluded[excluded_cursor].begin as usize
        };
        let mut visit_range = |begin: usize, end: usize| {
            for index in begin..end {
                if !is_excluded(index) {
                    callback(index);
                }
            }
        };
        if self.include_everything {
            visit_range(0, fragment_count);
            return;
        }
        for range in &self.included {
            visit_range(range.begin as usize, range.end as usize);
        }
    }
}

// Whether this inline box paints its own foreground (fragments and caret)
// instead of the containing block: it forms a group that content must be
// recorded inside.
fn paints_own_foreground<'a>(arena: &impl PaintRead, id: NodeSlotId, row: impl PaintRow<'a>) -> bool {
    arena.paintable_data(id).establishes_stacking_context() || row.is_positioned()
}

pub(crate) fn is_self_painting_inline(arena: &impl PaintRead, id: NodeSlotId) -> bool {
    arena
        .node(id)
        .is_some_and(|row| row.is_fragmented_inline() && paints_own_foreground(arena, id, row))
}

/// Keep each ancestor's row for both the paint checks and the next step up the tree.
fn find_inline_ancestor<'a, A: PaintRead>(
    arena: &'a A,
    node: NodeSlotId,
    include: impl Fn(NodeSlotId, A::Row<'a>) -> bool,
) -> Option<NodeSlotId> {
    let mut candidate = arena.node_parent_if_live(node)?;
    while !candidate.is_invalid() {
        let row = arena.node(candidate)?;
        let display = row.style()?.display();
        if !display.is_inline_outside() || !display.is_flow_inside() {
            break;
        }
        if row.is_fragmented_inline() && include(candidate, row) {
            return Some(candidate);
        }
        candidate = row.parent();
    }
    None
}

pub(crate) fn nearest_fragmented_inline_ancestor(arena: &impl PaintRead, node: NodeSlotId) -> Option<NodeSlotId> {
    find_inline_ancestor(arena, node, |_, _| true)
}

pub(crate) fn nearest_self_painting_inline_box(arena: &impl PaintRead, node: NodeSlotId) -> Option<NodeSlotId> {
    find_inline_ancestor(arena, node, |candidate, row| {
        arena.paintable_row_is_populated(candidate) && paints_own_foreground(arena, candidate, row)
    })
}

pub(crate) fn assign_fragment_ownership(layout_arena: &mut impl PaintableRowsWrite, viewport: NodeSlotId) {
    let mut stack = vec![viewport];
    while let Some(current) = stack.pop() {
        if let Some(next) = crate::painting::paint_order::next_paint_sibling(&*layout_arena, current)
            && current != viewport
        {
            stack.push(next);
        }
        if let Some(first_child) = crate::painting::paint_order::first_paint_child(&*layout_arena, current) {
            stack.push(first_child);
        }
        if node_painting::has_lines(&*layout_arena, current)
            && !layout_arena.committed_side_data(current).inline_box_pieces().is_empty()
        {
            assign_for_block(layout_arena, current);
        }
    }
}

pub(crate) fn assign_fragment_ownership_for_pending_line_roots(layout_arena: &mut LayoutNodeArena) {
    let mut line_roots = layout_arena.take_line_roots_needing_fragment_ownership();
    line_roots.sort_unstable_by_key(|slot| (slot.index, slot.generation()));
    line_roots.dedup();
    let mut paintable_rows = layout_arena.paintable_rows_mut();
    for line_root in line_roots {
        if paintable_rows.paintable_row_is_populated(line_root)
            && node_painting::has_lines(&paintable_rows, line_root)
            && !paintable_rows
                .committed_side_data(line_root)
                .inline_box_pieces()
                .is_empty()
        {
            assign_for_block(&mut paintable_rows, line_root);
        }
    }
}

pub(crate) fn compute_fragment_ownership_for_block(
    layout_arena: &impl PaintRead,
    block: NodeSlotId,
) -> Vec<(NodeSlotId, FragmentOwnershipFilter)> {
    collect_fragment_ownership(layout_arena, block, |_| {})
}

fn collect_fragment_ownership(
    layout_arena: &impl PaintRead,
    block: NodeSlotId,
    mut visit_inline_box: impl FnMut(NodeSlotId),
) -> Vec<(NodeSlotId, FragmentOwnershipFilter)> {
    let mut block_filter = FragmentOwnershipFilter::everything();

    let mut owners: Vec<NodeSlotId> = Vec::new();
    let mut owner_indices: FastMap<NodeSlotId, usize> = FastMap::default();
    let mut filters: Vec<FragmentOwnershipFilter> = Vec::new();
    let mut nearest_self_painting_cache: FastMap<NodeSlotId, Option<NodeSlotId>> = FastMap::default();
    let filter_index = |owners: &mut Vec<NodeSlotId>,
                        owner_indices: &mut FastMap<NodeSlotId, usize>,
                        filters: &mut Vec<FragmentOwnershipFilter>,
                        owner: NodeSlotId|
     -> usize {
        if let Some(&index) = owner_indices.get(&owner) {
            return index;
        }
        let index = owners.len();
        owners.push(owner);
        owner_indices.insert(owner, index);
        filters.push(FragmentOwnershipFilter::default());
        index
    };
    let mut cached_nearest_self_painting = |node: NodeSlotId| -> Option<NodeSlotId> {
        *nearest_self_painting_cache
            .entry(node)
            .or_insert_with(|| nearest_self_painting_inline_box(layout_arena, node))
    };

    let side = layout_arena.committed_side_data(block);
    for piece in side.inline_box_pieces() {
        let Some(row) = layout_arena.node(piece.node) else {
            continue;
        };
        if !layout_arena.paintable_row_is_populated(piece.node) || !row.is_fragmented_inline() {
            continue;
        }
        // A box that lost all its fragments may still have a filter to clear.
        visit_inline_box(piece.node);
        if !paints_own_foreground(layout_arena, piece.node, row) {
            continue;
        }
        let index = filter_index(&mut owners, &mut owner_indices, &mut filters, piece.node);
        if piece.fragment_count == 0 {
            continue;
        }
        let ranges = || {
            piece.fragment_ranges().map(|range| FragmentRange {
                begin: range.start,
                end: range.end,
            })
        };
        filters[index].included.extend(ranges());
        // The nearest self-painting box above owns the surrounding content but must not paint this
        // box's subtree; content outside any such box falls to the block.
        if let Some(enclosing_owner) = cached_nearest_self_painting(piece.node) {
            let index = filter_index(&mut owners, &mut owner_indices, &mut filters, enclosing_owner);
            filters[index].excluded.extend(ranges());
        } else {
            block_filter.excluded.extend(ranges());
        }
    }

    block_filter.excluded.sort_by_key(|range| range.begin);
    for filter in &mut filters {
        filter.included.sort_by_key(|range| range.begin);
        filter.excluded.sort_by_key(|range| range.begin);
    }

    if let Some(content) = side.inline_content.as_ref()
        && !content.items.is_empty()
    {
        let mut fragment_owner = vec![usize::MAX; content.fragments.len()];
        for (owner_idx, filter) in filters.iter().enumerate() {
            filter.for_each_owned_fragment_index(content.fragments.len(), |frag_index| {
                if frag_index < fragment_owner.len() {
                    fragment_owner[frag_index] = owner_idx;
                }
            });
        }
        let mut block_owned_items = Vec::new();
        let mut owner_owned_items: Vec<Vec<u32>> = vec![Vec::new(); owners.len()];
        for (item_index, item) in content.items.iter().enumerate() {
            let item_index = item_index as u32;
            match *item {
                InlineItem::BoxPiece(piece_index) => {
                    let piece = &content.inline_box_pieces[piece_index as usize];
                    if !layout_arena.paintable_row_is_populated(piece.node) {
                        continue;
                    }
                    let owner = if is_self_painting_inline(layout_arena, piece.node) {
                        piece.node
                    } else {
                        cached_nearest_self_painting(piece.node).unwrap_or(block)
                    };
                    if owner == block {
                        block_owned_items.push(item_index);
                    } else if let Some(&owner_idx) = owner_indices.get(&owner) {
                        owner_owned_items[owner_idx].push(item_index);
                    }
                }
                InlineItem::TextFragment(frag_index) | InlineItem::AtomicInline(frag_index) => {
                    let owner_idx = fragment_owner
                        .get(frag_index as usize)
                        .copied()
                        .unwrap_or(usize::MAX);
                    if owner_idx == usize::MAX {
                        if block_filter.owns_fragment(frag_index) {
                            block_owned_items.push(item_index);
                        }
                    } else {
                        owner_owned_items[owner_idx].push(item_index);
                    }
                }
            }
        }
        block_filter.owned_items = Some(block_owned_items);
        for (filter, owned_items) in filters.iter_mut().zip(owner_owned_items) {
            filter.owned_items = Some(owned_items);
        }
    }

    let mut owners_with_filters = Vec::with_capacity(owners.len() + 1);
    owners_with_filters.push((block, block_filter));
    for (owner, filter) in owners.into_iter().zip(filters) {
        owners_with_filters.push((owner, filter));
    }
    owners_with_filters
}

fn assign_for_block(layout_arena: &mut impl PaintableRowsWrite, block: NodeSlotId) {
    use crate::painting::record::change_ticks::RowPaintChange;

    // Most inlines paint with the block and have no filter to clear.
    let mut previous_owners = Vec::new();
    let owners_with_filters = collect_fragment_ownership(&*layout_arena, block, |node| {
        if layout_arena.has_previous_fragment_ownership(node) {
            previous_owners.push(node);
        }
    });
    let mut boxes_with_previous_filters: FastMap<NodeSlotId, std::sync::Arc<FragmentOwnershipFilter>> =
        FastMap::default();
    for node in previous_owners {
        if let Some(previous) = layout_arena.take_previous_fragment_ownership(node) {
            boxes_with_previous_filters.insert(node, previous);
        }
    }
    if let Some(previous) = layout_arena.take_previous_fragment_ownership(block) {
        boxes_with_previous_filters.insert(block, previous);
    }
    for (owner, filter) in owners_with_filters {
        let unchanged = boxes_with_previous_filters
            .get(&owner)
            .is_some_and(|previous| **previous == filter);
        if !unchanged {
            layout_arena.note_paint_change(
                owner,
                RowPaintChange::DRAWING | RowPaintChange::HIT_TESTING | RowPaintChange::ORDER,
            );
        }
        layout_arena.committed_side_data_mut(owner).fragment_ownership = Some(std::sync::Arc::new(filter));
    }
    for previous_owner in boxes_with_previous_filters.into_keys() {
        if layout_arena
            .committed_side_data(previous_owner)
            .fragment_ownership
            .is_none()
        {
            layout_arena.note_paint_change(
                previous_owner,
                RowPaintChange::DRAWING | RowPaintChange::HIT_TESTING | RowPaintChange::ORDER,
            );
        }
    }
}

pub(crate) fn effective_filter(layout_arena: &impl PaintRead, paintable: NodeSlotId) -> FragmentOwnershipFilter {
    if let Some(filter) = &layout_arena.committed_side_data(paintable).fragment_ownership {
        return FragmentOwnershipFilter::clone(filter);
    }
    if node_painting::has_lines(layout_arena, paintable) {
        return FragmentOwnershipFilter::everything();
    }
    FragmentOwnershipFilter::default()
}
